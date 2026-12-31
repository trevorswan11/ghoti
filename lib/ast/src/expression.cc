#include "ast/expression.hh"

#include <algorithm>
#include <concepts>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/ast.hh"
#include "ast/attributes.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/parser.hh"
#include "ast/primitive.hh"
#include "ast/region.hh"
#include "ast/statement.hh"
#include "ast/type.hh"
#include "support/counter.hh"
#include "support/diagnostic.hh"
#include "support/int128.hh"
#include "syntax/builtins.hh"
#include "syntax/error.hh"
#include "syntax/precedence.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::ast {

auto array_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    auto       null_terminated{false};

    stdx::option<expr_handle> size;
    auto                      slice_shape{false};
    if (parser.peek_token_is(syntax::token_type_t::RBRACKET)) {
        // `[]T` with nothing between the brackets: a slice type, never a literal
        slice_shape = true;
    } else if (parser.peek_token_is(syntax::token_type_t::NULL_TERMINATED)) {
        // `[:0]T`: a null-terminated slice type
        parser.advance();
        slice_shape     = true;
        null_terminated = true;
    } else {
        parser.advance();
        if (!parser.current_token_is(syntax::token_type_t::UNDERSCORE)) {
            // An array's length is fixed at compile time, so a parameter it reads is too
            const ast::parser::array_length_scope length_scope{parser};
            size.emplace(TRY(parser.parse_expression()));
        }

        // The null terminated marker comes after the size for explicitly sized types
        if (parser.peek_token_is(syntax::token_type_t::NULL_TERMINATED)) {
            parser.advance();
            null_terminated = true;
        }
    }

    TRY(parser.expect_peek(syntax::token_type_t::RBRACKET));

    // `[]align(n) T` and `[]'r T` as values are slice types, as `^align(n) T` is the pointer type
    if (slice_shape && (explicit_type::alignment_ahead(parser) ||
                        parser.peek_token_is(syntax::token_type_t::REGION))) {
        const auto type{
            TRY(explicit_type::parse_aligned_slice(parser, start_token, null_terminated))};
        return parser.add_expr<type_expr>(start_token, type);
    }

    auto mut_elements{false};
    auto poly_elements{false};
    if (parser.peek_token_is(syntax::token_type_t::MUT)) {
        parser.advance();
        if (!slice_shape) {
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

    const auto item_type{TRY(explicit_type::parse(parser, true))};

    const auto has_initializer{parser.peek_token_is(syntax::token_type_t::LBRACE)};
    if (slice_shape && has_initializer) {
        // `[]T{ ... }` is not a valid slice literal
        return make_syntax_err(
            "Array literals must be initialized with an implicit or explicit size",
            syntax::error::MISSING_ARRAY_SIZE_TOKEN,
            start_token);
    }

    // No initializer brace: this expression denotes a slice/array *type* value.
    if (!has_initializer) {
        return parser.add_expr<array_expr>(start_token,
                                           size,
                                           null_terminated,
                                           mut_elements,
                                           true,
                                           false,
                                           item_type,
                                           std::vector<expr_handle>{},
                                           poly_elements);
    }

    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));

    // Current token is either the LBRACE at the start or a comma before parsing
    std::vector<expr_handle> items;
    bool                     force_break{false};
    while (!parser.peek_token_is(syntax::token_type_t::RBRACE) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        parser.advance();
        items.emplace_back(TRY(parser.parse_expression()));
        if (!parser.peek_token_is(syntax::token_type_t::RBRACE)) {
            TRY(parser.expect_peek(syntax::token_type_t::COMMA));
            // A comma right before `}` is a trailing comma: keep one item per line.
            force_break = parser.peek_token_is(syntax::token_type_t::RBRACE);
        }
    }

    TRY(parser.expect_peek(syntax::token_type_t::RBRACE));
    return parser.add_expr<array_expr>(start_token,
                                       size,
                                       null_terminated,
                                       mut_elements,
                                       false,
                                       force_break,
                                       item_type,
                                       std::move(items),
                                       poly_elements);
}

namespace {

[[nodiscard]] auto map_asm_option(std::string_view name) noexcept
    -> stdx::option<asm_expr::option> {
    if (name == "volatile") { return asm_expr::option::VOLATILE; }
    if (name == "noreturn") { return asm_expr::option::NORETURN; }
    if (name == "intel") { return asm_expr::option::INTEL; }
    if (name == "att") { return asm_expr::option::ATT; }
    if (name == "align_stack") { return asm_expr::option::ALIGN_STACK; }
    return stdx::none;
}

// Parses one `"<constraint>" = <expr>` / `"<constraint>" = _` operand entry
[[nodiscard]] auto parse_asm_operand(ast::parser& parser)
    -> stdx::result<asm_expr::operand, syntax::diagnostic> {
    if (!parser.peek_token_is(syntax::token_type_t::STRING)) {
        return make_syntax_err("An asm operand must begin with a constraint string literal",
                               syntax::error::ASM_MALFORMED_OPERAND,
                               parser.get_peek_token());
    }
    parser.advance();
    const string_handle constraint{TRY(string_expr::parse(parser))};
    TRY(parser.expect_peek(syntax::token_type_t::ASSIGN));

    stdx::option<expr_handle> value;
    if (parser.peek_token_is(syntax::token_type_t::UNDERSCORE)) {
        parser.advance();
    } else {
        parser.advance();
        value.emplace(TRY(parser.parse_expression()));
    }
    return asm_expr::operand{constraint, value};
}

template <typename Fn>
[[nodiscard]] auto parse_asm_paren_list(ast::parser& parser, Fn&& element, bool& force_break)
    -> stdx::result<void, syntax::diagnostic> {
    TRY(parser.expect_peek(syntax::token_type_t::LPAREN));
    while (!parser.peek_token_is(syntax::token_type_t::RPAREN) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        TRY(element());
        if (!parser.peek_token_is(syntax::token_type_t::RPAREN)) {
            TRY(parser.expect_peek(syntax::token_type_t::COMMA));
            // A comma right before `)` is a trailing comma: keep one operand per line.
            if (parser.peek_token_is(syntax::token_type_t::RPAREN)) { force_break = true; }
        }
    }
    return parser.expect_peek(syntax::token_type_t::RPAREN);
}

} // namespace

auto asm_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    // An optional explicit result type precedes the brace body: `asm u32 { ... }`
    stdx::option<explicit_type_id> result_type;
    if (!parser.peek_token_is(syntax::token_type_t::LBRACE)) {
        result_type.emplace(TRY(explicit_type::parse(parser, true)));
    }
    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));

    stdx::option<string_handle> tmpl;
    std::vector<operand>        outputs;
    std::vector<operand>        inputs;
    std::vector<string_handle>  clobbers;
    std::vector<option>         options;
    bool                        seen_template{false}, seen_outputs{false}, seen_inputs{false};
    bool                        seen_clobbers{false}, seen_options{false};
    bool                        force_break{false};

    const auto reject_duplicate =
        [&](bool& flag, const syntax::token_t& key) -> stdx::result<void, syntax::diagnostic> {
        if (flag) {
            return make_syntax_err(fmt::format("Duplicate asm clause '{}'", key.slice),
                                   syntax::error::ASM_DUPLICATE_CLAUSE,
                                   key);
        }
        flag = true;
        return {};
    };

    while (!parser.peek_token_is(syntax::token_type_t::RBRACE) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        TRY(parser.expect_peek(syntax::token_type_t::IDENT));
        const auto key_token{parser.get_current_token()};
        const auto key{key_token.slice};
        TRY(parser.expect_peek(syntax::token_type_t::COLON));

        if (key == "template") {
            TRY(reject_duplicate(seen_template, key_token));
            if (!parser.peek_token_is(syntax::token_type_t::STRING) &&
                !parser.peek_token_is(syntax::token_type_t::MULTILINE_STRING)) {
                return make_syntax_err("The asm 'template' clause requires a string literal",
                                       syntax::error::ASM_MISSING_TEMPLATE,
                                       parser.get_peek_token());
            }
            parser.advance();
            tmpl.emplace(string_handle{TRY(string_expr::parse(parser))});
        } else if (key == "outputs") {
            TRY(reject_duplicate(seen_outputs, key_token));
            TRY(parse_asm_paren_list(
                parser,
                [&] -> stdx::result<void, syntax::diagnostic> {
                    outputs.emplace_back(TRY(parse_asm_operand(parser)));
                    return {};
                },
                force_break));
        } else if (key == "inputs") {
            TRY(reject_duplicate(seen_inputs, key_token));
            TRY(parse_asm_paren_list(
                parser,
                [&] -> stdx::result<void, syntax::diagnostic> {
                    inputs.emplace_back(TRY(parse_asm_operand(parser)));
                    return {};
                },
                force_break));
        } else if (key == "clobbers") {
            TRY(reject_duplicate(seen_clobbers, key_token));
            TRY(parse_asm_paren_list(
                parser,
                [&] -> stdx::result<void, syntax::diagnostic> {
                    if (!parser.peek_token_is(syntax::token_type_t::STRING)) {
                        return make_syntax_err("An asm clobber must be a string literal",
                                               syntax::error::ASM_MALFORMED_OPERAND,
                                               parser.get_peek_token());
                    }
                    parser.advance();
                    clobbers.emplace_back(string_handle{TRY(string_expr::parse(parser))});
                    return {};
                },
                force_break));
        } else if (key == "options") {
            TRY(reject_duplicate(seen_options, key_token));
            TRY(parse_asm_paren_list(
                parser,
                [&] -> stdx::result<void, syntax::diagnostic> {
                    // Some (`volatile`, `noreturn`) are reserved keywords
                    parser.advance();
                    const auto opt_token{parser.get_current_token()};
                    const auto opt{map_asm_option(opt_token.slice)};
                    if (!opt) {
                        return make_syntax_err(
                            fmt::format("Unknown asm option '{}'", opt_token.slice),
                            syntax::error::ASM_UNKNOWN_OPTION,
                            opt_token);
                    }
                    options.emplace_back(*opt);
                    return {};
                },
                force_break));
        } else {
            return make_syntax_err(fmt::format("Unknown asm clause '{}'", key),
                                   syntax::error::ASM_UNKNOWN_CLAUSE,
                                   key_token);
        }

        if (!parser.peek_token_is(syntax::token_type_t::RBRACE)) {
            TRY(parser.expect_peek(syntax::token_type_t::COMMA));
        }
    }
    TRY(parser.expect_peek(syntax::token_type_t::RBRACE));

    if (!tmpl) {
        return make_syntax_err("An asm block requires a 'template' clause",
                               syntax::error::ASM_MISSING_TEMPLATE,
                               start_token);
    }

    return parser.add_expr<asm_expr>(start_token,
                                     *tmpl,
                                     result_type,
                                     std::move(outputs),
                                     std::move(inputs),
                                     std::move(clobbers),
                                     std::move(options),
                                     force_break);
}

auto call_modifier_from_name(std::string_view name) noexcept -> stdx::option<call_modifier> {
    if (name == "auto") { return call_modifier::AUTO; }
    if (name == "never_tail") { return call_modifier::NEVER_TAIL; }
    if (name == "never_inline") { return call_modifier::NEVER_INLINE; }
    if (name == "always_tail") { return call_modifier::ALWAYS_TAIL; }
    if (name == "always_inline") { return call_modifier::ALWAYS_INLINE; }
    if (name == "compile_time") { return call_modifier::COMPILE_TIME; }
    return stdx::none;
}

auto call_modifier_name(call_modifier modifier) noexcept -> std::string_view {
    switch (modifier) {
    case call_modifier::AUTO:          return "auto";
    case call_modifier::NEVER_TAIL:    return "never_tail";
    case call_modifier::NEVER_INLINE:  return "never_inline";
    case call_modifier::ALWAYS_TAIL:   return "always_tail";
    case call_modifier::ALWAYS_INLINE: return "always_inline";
    case call_modifier::COMPILE_TIME:  return "compile_time";
    default:                           return "auto";
    }
}

namespace {

[[nodiscard]] auto builds_type(syntax::builtin_t builtin) -> bool {
    switch (builtin) {
    case syntax::builtin_t::INT:
    case syntax::builtin_t::FLOAT:
    case syntax::builtin_t::POINTER:
    case syntax::builtin_t::REFERENCE:
    case syntax::builtin_t::SLICE:
    case syntax::builtin_t::ARRAY:
    case syntax::builtin_t::VECTOR:
    case syntax::builtin_t::FN:        return true;
    default:                           return false;
    }
}

// `@compiles({ ... })` and `@compileErrors({ ... })`: a block of code that is analyzed, never run
[[nodiscard]] auto parse_probe(ast::parser& parser, expr_handle function, syntax::builtin_t which)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    const auto start_token{parser.get_current_token()};
    if (!parser.peek_token_is(syntax::token_type_t::LBRACE)) {
        return make_syntax_err(fmt::format("'{0}' takes a block of code: `{0}({{ ... }})`",
                                           syntax::builtin_name(which)),
                               syntax::error::PROBE_WITHOUT_BLOCK,
                               parser.get_peek_token());
    }
    parser.advance();
    const auto block_token{parser.get_current_token()};
    const auto block{TRY([&] {
        const ast::parser::runtime_code_scope runtime{parser};
        return block_stmt::parse(parser, false);
    }())};
    const auto code{
        parser.add_expr<label_expr>(block_token, stdx::option<identifier_handle>{}, block)};
    if (parser.peek_token_is(syntax::token_type_t::COMMA)) { parser.advance(); }
    TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    return parser.add_expr<call_expr>(start_token,
                                      function,
                                      std::vector<call_expr::argument>{code},
                                      false,
                                      std::vector<bool>{false});
}

} // namespace

auto call_expr::parse(ast::parser& parser, expr_handle function)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto            start_token{parser.get_current_token()};
    std::vector<argument> arguments;
    std::vector<bool>     pack_expansions;
    const auto            builtin{function->get_builtin()};
    if (builtin == syntax::builtin_t::COMPILES || builtin == syntax::builtin_t::COMPILE_ERRORS) {
        return parse_probe(parser, function, *builtin);
    }
    const auto type_only_scope{[&] -> stdx::option<counter<u32>::guard> {
        if (!builtin) { return stdx::none; }
        switch (*builtin) {
        case syntax::builtin_t::TYPE_OF:
        case syntax::builtin_t::SIZE_OF:
        case syntax::builtin_t::ALIGN_OF:
        case syntax::builtin_t::BIT_SIZE_OF: return parser.enter_type_only_operand();
        default:                             return stdx::none;
        }
    }()};
    // `@Vector(n, T)` builds its type at compile time
    stdx::option<ast::parser::array_length_scope> type_construction_scope;
    if (builtin && builds_type(*builtin)) { type_construction_scope.emplace(parser); }

    // Guaranteed to roll back if there is an error, which it hands back for reporting
    const auto try_parse_expr_argument = [&] -> stdx::option<syntax::diagnostic> {
        // Try an expression first to prevent ambiguity between reference operators
        ast::parser::transaction transaction{parser};
        parser.advance();
        auto expr{parser.parse_expression()};
        if (!expr) { return std::move(expr.error()); }
        transaction.commit();
        arguments.emplace_back(*expr);
        pack_expansions.emplace_back(false);
        return stdx::none;
    };

    bool force_break{false};
    bool closed{true};
    while (!parser.peek_token_is(syntax::token_type_t::RPAREN) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        if (parser.peek_token_is(syntax::token_type_t::COMMA)) {
            return make_syntax_err("A comma implies an argument but none were found",
                                   syntax::error::COMMA_WITH_MISSING_CALL_ARGUMENT,
                                   parser.get_peek_token());
        }

        // Advance cannot be called here since explicit type relies on peek, not current
        const bool opens_capture{parser.in_pattern() &&
                                 (parser.peek_token_is(syntax::token_type_t::BW_OR) ||
                                  parser.peek_token_is(syntax::token_type_t::UNDERSCORE))};
        const auto argument_start{parser.get_peek_token()};
        if (const auto failed{parser.failed_argument(argument_start)}) {
            return stdx::err{*failed};
        }
        if (auto expr_error{try_parse_expr_argument()}) {
            // A capture is never a type, so its own error is the one to report
            if (opens_capture) { return stdx::err{std::move(*expr_error)}; }

            // Neither parse fits: the expression's error pinpoints the mistake far more often
            auto type_arg{explicit_type::parse(parser)};
            if (!type_arg) {
                parser.note_failed_argument(argument_start, *expr_error);
                return stdx::err{std::move(*expr_error)};
            }
            // A capture clause or a body after it means a closure, whose own error is the one
            if (parser.peek_token_is(syntax::token_type_t::BW_OR) ||
                parser.peek_token_is(syntax::token_type_t::LBRACE)) {
                parser.note_failed_argument(argument_start, *expr_error);
                return stdx::err{std::move(*expr_error)};
            }
            arguments.emplace_back(*type_arg);
            pack_expansions.emplace_back(false);
        } else if (parser.peek_token_is(syntax::token_type_t::ELLIPSIS)) {
            // `f(pre, rest..., post)`: the argument just parsed is a pack expansion.
            parser.advance();
            pack_expansions.back() = true;
        }
        if (parser.ends_arguments()) {
            closed = false;
            break;
        }
        if (!parser.peek_token_is(syntax::token_type_t::RPAREN)) {
            TRY(parser.expect_peek(syntax::token_type_t::COMMA));
            // A comma right before `)` is a trailing comma: keep one argument per line.
            force_break = parser.peek_token_is(syntax::token_type_t::RPAREN);
        }
    }
    if (closed) { TRY(parser.expect_peek(syntax::token_type_t::RPAREN)); }

    // `@call(modifier, f, args...)` is a call of `f`; everything else about calls applies to it
    if (builtin == syntax::builtin_t::CALL) {
        const auto modifier{arguments.size() >= 2 ? arguments[0].as_opt<expr_handle>()
                                                  : stdx::none};
        const auto callee{arguments.size() >= 2 ? arguments[1].as_opt<expr_handle>() : stdx::none};
        if (!modifier || !callee || pack_expansions[0] || pack_expansions[1]) {
            return make_syntax_err("'@call' takes a modifier and a function, then the arguments: "
                                   "`@call(.never_inline, f, x, y)`",
                                   syntax::error::MALFORMED_CALL_BUILTIN,
                                   start_token);
        }
        // Copied first: the handles above refer into `arguments`
        const expr_handle modifier_h{*modifier};
        const expr_handle callee_h{*callee};
        arguments.erase(arguments.begin(), arguments.begin() + 2);
        pack_expansions.erase(pack_expansions.begin(), pack_expansions.begin() + 2);
        return parser.add_expr<call_expr>(start_token,
                                          callee_h,
                                          std::move(arguments),
                                          force_break,
                                          std::move(pack_expansions),
                                          modifier_h);
    }

    return parser.add_expr<call_expr>(
        start_token, function, std::move(arguments), force_break, std::move(pack_expansions));
}

namespace {

// An expression in a position that `enabled` makes compile-time (a `comptime` header)
auto parse_compile_time_expression(ast::parser& parser, bool enabled)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    const ast::parser::compile_time_scope cx_scope{parser, enabled};
    return parser.parse_expression();
}

} // namespace

auto do_while_loop_expr::parse(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    return parse(parser, false);
}

auto do_while_loop_expr::parse(ast::parser& parser, bool is_unrolled)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));

    const block_handle block{TRY(block_stmt::parse(parser))};
    TRY(parser.expect_peek(syntax::token_type_t::WHILE));

    TRY(parser.expect_peek(syntax::token_type_t::LPAREN));

    if (parser.peek_token_is(syntax::token_type_t::RPAREN)) {
        return make_syntax_err("While loops must have a condition",
                               syntax::error::WHILE_MISSING_CONDITION,
                               parser.get_current_token());
    }
    parser.advance();

    // There's no continuation or non break clause so this is easy :)
    const auto condition{TRY(parse_compile_time_expression(parser, is_unrolled))};
    TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    return parser.add_expr<do_while_loop_expr>(start_token, block, condition, is_unrolled);
}

namespace {

[[nodiscard]] auto deconstruct_member(ast::parser& parser, stmt_handle member)
    -> stdx::result<member_handle, syntax::diagnostic> {
    switch (member->get_kind()) {
    case node_kind::DECL_STATEMENT:
    case node_kind::IMPORT_STATEMENT: return member_handle{member};
    default:
        return make_syntax_err("Members must be declarations or imports",
                               syntax::error::INVALID_MEMBER,
                               parser.get_span_of(*member));
    }
}

// Returns an actual value only if a terminal condition was found
[[nodiscard]] auto validate_member_decl(ast::parser& parser, member_handle member) noexcept
    -> stdx::option<std::string_view> {
    return parser.get_ast()[*member].visit(
        [](const decl_stmt& decl) -> stdx::option<std::string_view> {
            if (decl.destructure || decl.is_synthesized) {
                return "Member declarations can't destructure; bind each member by name";
            }
            // Members that violate this wouldn't be usable with C
            if (decl.has_modifier(decl_modifiers::EXTERN) ||
                decl.has_modifier(decl_modifiers::EXPORT)) {
                return "Member declarations may neither be marked extern nor export";
            }
            return stdx::none;
        },
        [](const import_stmt& import) -> stdx::option<std::string_view> {
            if (!import.taken) { return stdx::none; }
            return "An import among a type's members can't take names out of its module; give it "
                   "a name";
        },
        [](const auto&) -> stdx::option<std::string_view> { return stdx::none; });
}

template <typename Item, typename ParseOne>
[[nodiscard]] auto
parse_aggregate_cfg_group(ast::parser& parser, usize position, const ParseOne& parse_one)
    -> stdx::result<cfg_item_group<Item>, syntax::diagnostic> {
    using tt    = syntax::token_type_t;
    using group = cfg_item_group<Item>;
    using arm   = group::arm;

    // Current token is `)` (just after a predicate) or `else`; peek is `{` or an item.
    const auto parse_arm =
        [&](stdx::option<expr_handle> predicate) -> stdx::result<arm, syntax::diagnostic> {
        arm   parsed{.predicate = predicate, .items = {}, .close = stdx::none};
        auto& items{parsed.items};
        if (parser.peek_token_is(tt::LBRACE)) {
            parser.advance(); // current == {
            while (!parser.peek_token_is(tt::RBRACE) && !parser.peek_token_is(tt::END)) {
                if (parser.peek_token_is(tt::COMMA)) {
                    parser.advance();
                    continue;
                }
                items.emplace_back(TRY(parse_one(parser)));
                if constexpr (std::same_as<Item, member_handle>) {
                    parser.append_synthesized(items);
                }
            }
            TRY(parser.expect_peek(tt::RBRACE));
            const auto& close{parser.get_current_token()};
            parsed.close.emplace(close.line, close.column);
        } else {
            items.emplace_back(TRY(parse_one(parser)));
            if constexpr (std::same_as<Item, member_handle>) { parser.append_synthesized(items); }
            if (parser.peek_token_is(tt::COMMA)) { parser.advance(); }
        }
        return parsed;
    };

    std::vector<arm> arms;
    const auto       start_token{parser.get_current_token()};
    const auto       predicate{TRY(parser.parse_cfg_predicate())};
    if (parser.peek_token_is(tt::SEMICOLON)) {
        return make_syntax_err("A file's `@cfg(...);` must come before everything else in it",
                               syntax::error::MISPLACED_FILE_CFG,
                               start_token);
    }
    arms.emplace_back(TRY(parse_arm(predicate)));

    while (parser.peek_token_is(tt::ELSE)) {
        parser.advance(); // current == else
        if (parser.peek_token_is(tt::BUILTIN_CFG)) {
            parser.advance(); // current == @cfg
            const auto else_predicate{TRY(parser.parse_cfg_predicate())};
            arms.emplace_back(TRY(parse_arm(else_predicate)));
        } else {
            arms.emplace_back(TRY(parse_arm(stdx::none)));
            break; // a predicate-less `else` terminates the chain
        }
    }

    return group{position, std::move(arms)};
}

// Parses one aggregate member (peek is its first token) and validates it.
[[nodiscard]] auto parse_one_member(ast::parser& parser)
    -> stdx::result<member_handle, syntax::diagnostic> {
    const auto doc_floor{parser.get_current_token().line};
    parser.advance();
    const auto parsed{TRY(parser.parse_statement())};
    const auto member{TRY(deconstruct_member(parser, parsed))};
    if (const auto err_msg{validate_member_decl(parser, member)}) {
        return make_syntax_err(
            std::string{*err_msg}, syntax::error::INVALID_MEMBER, parser.get_span_of(*member));
    }

    // Carry a leading `///` block onto a `const` / `let` / `let mut` member the same way top-level
    // decls get theirs, so it is available on hover.
    if (const auto decl{parser.get_ast().get_as_opt<decl_stmt>(*member)}) {
        parser.attach_member_doc(decl->name, doc_floor);
    }
    return member;
}
// The level a `pub` at the peek token gives, and the file's own where there is none
[[nodiscard]] auto try_parse_access(ast::parser& parser)
    -> stdx::result<access_level, syntax::diagnostic> {
    if (!parser.peek_token_is(syntax::token_type_t::PUBLIC)) { return access_level::FILE; }
    parser.advance();
    return parser.parse_access();
}

// Moves past a `pub` at the peek token while looking ahead, false when it is malformed
[[nodiscard]] auto skip_access(ast::parser& parser) -> bool {
    return try_parse_access(parser).has_value();
}

using member_cfg_group = cfg_item_group<member_handle>;

// Reports whether its first @cfg arm holds members rather than fields/variants
[[nodiscard]] auto cfg_group_targets_members(ast::parser& parser) -> bool {
    using tt = syntax::token_type_t;
    const ast::parser::transaction tx{parser};
    parser.advance(); // current == @cfg
    if (!parser.peek_token_is(tt::LPAREN)) { return false; }
    parser.advance(); // current == (
    usize depth{1};
    while (depth > 0 && !parser.current_token_is(tt::END)) {
        parser.advance();
        if (parser.current_token_is(tt::LPAREN)) {
            ++depth;
        } else if (parser.current_token_is(tt::RPAREN)) {
            --depth;
        }
    }
    if (parser.peek_token_is(tt::LBRACE)) { parser.advance(); }
    if (parser.peek_token_is(tt::AT_LBRACKET)) {
        parser.advance();
        if (!parse_attribute_list(parser)) { return false; }
    }
    if (!skip_access(parser)) { return false; }
    return parser.get_peek_token().is_member_token();
}

// The members of an aggregate, and its `test` blocks where `tests` takes them
[[nodiscard]] auto parse_members(ast::parser&                   parser,
                                 const syntax::token_t&         opener,
                                 std::vector<member_cfg_group>& cfg_groups,
                                 std::vector<stmt_handle>*      tests)
    -> stdx::result<member_list, syntax::diagnostic> {
    member_list members;
    while (!parser.at_body_end(opener)) {
        if (parser.peek_token_is(syntax::token_type_t::TEST)) {
            parser.advance(); // current == test
            if (!tests) {
                return make_syntax_err(
                    "A `test` block belongs at the top level or in a struct, union or enum",
                    syntax::error::UNEXPECTED_TOKEN,
                    parser.get_current_token());
            }
            tests->emplace_back(TRY(test_stmt::parse(parser)));
            continue;
        }
        if (parser.peek_token_is(syntax::token_type_t::BUILTIN_CFG)) {
            parser.advance(); // current == @cfg
            cfg_groups.emplace_back(TRY(parse_aggregate_cfg_group<member_handle>(
                parser, members.size(), parse_one_member)));
            if (parser.peek_token_is(syntax::token_type_t::COMMA)) { parser.advance(); }
            continue;
        }
        members.emplace_back(TRY(parse_one_member(parser)));
        parser.append_synthesized(members);
    }
    return members;
}

// Whether the `@[...]` at the peek token precedes a member declaration rather than a field
[[nodiscard]] auto attributes_precede_member(ast::parser& parser) -> bool {
    const ast::parser::transaction tx{parser};
    parser.advance(); // current == @[
    if (!parse_attribute_list(parser)) { return false; }
    if (!skip_access(parser)) { return false; }
    return parser.get_peek_token().is_member_token();
}

// A field's optional leading `@[...]`; leaves the peek token on the field's first token
[[nodiscard]] auto try_parse_field_attributes(ast::parser& parser)
    -> stdx::result<stdx::option<attribute_list>, syntax::diagnostic> {
    if (!parser.peek_token_is(syntax::token_type_t::AT_LBRACKET)) { return stdx::none; }
    parser.advance();
    return TRY(parse_attribute_list(parser));
}

[[nodiscard]] auto parse_struct_field(ast::parser& parser)
    -> stdx::result<struct_expr::field, syntax::diagnostic> {
    using tt = syntax::token_type_t;
    const auto doc_floor{parser.get_current_token().line};
    auto       attributes{TRY(try_parse_field_attributes(parser))};
    const auto access{TRY(try_parse_access(parser))};
    // `mut` lets the field be written through a shared reference to the struct
    const bool is_mutable{parser.peek_token_is(tt::MUT)};
    if (is_mutable) { parser.advance(); }

    TRY(parser.expect_peek(tt::IDENT));
    identifier_handle ident{TRY(identifier_expr::parse(parser))};
    parser.attach_member_doc(ident, doc_floor);
    TRY(parser.expect_peek(tt::COLON));
    const auto                type{TRY(explicit_type::parse(parser))};
    stdx::option<expr_handle> value;
    if (parser.peek_token_is(tt::ASSIGN)) {
        parser.advance(2);
        value.emplace(TRY(parser.parse_expression()));
    }
    if (access != access_level::FILE) { ident->set_token_type(mark_of(access)); }
    return struct_expr::field{ident, type, value, std::move(attributes), is_mutable};
}

[[nodiscard]] auto parse_union_field(ast::parser& parser)
    -> stdx::result<union_expr::field, syntax::diagnostic> {
    using tt = syntax::token_type_t;
    const auto doc_floor{parser.get_current_token().line};
    auto       attributes{TRY(try_parse_field_attributes(parser))};
    TRY(parser.expect_peek(tt::IDENT));
    const identifier_handle ident{TRY(identifier_expr::parse(parser))};
    parser.attach_member_doc(ident, doc_floor);
    TRY(parser.expect_peek(tt::COLON));
    const auto type{TRY(explicit_type::parse(parser))};
    return union_expr::field{ident, type, std::move(attributes)};
}

[[nodiscard]] auto parse_enumeration(ast::parser& parser)
    -> stdx::result<enum_expr::enumeration, syntax::diagnostic> {
    using tt = syntax::token_type_t;
    const auto doc_floor{parser.get_current_token().line};
    TRY(parser.expect_peek(tt::IDENT));
    const identifier_handle ident{TRY(identifier_expr::parse(parser))};
    parser.attach_member_doc(ident, doc_floor);
    stdx::option<expr_handle> value;
    if (parser.peek_token_is(tt::ASSIGN)) {
        parser.advance(2);
        value.emplace(TRY(parser.parse_expression()));
    }
    return enum_expr::enumeration{ident, value};
}

} // namespace

auto enum_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    stdx::option<explicit_type_id> underlying;
    if (parser.peek_token_is(syntax::token_type_t::COLON)) {
        parser.advance();
        underlying.emplace(TRY(explicit_type::parse(parser)));
    }
    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));

    bool                     non_exhaustive{false};
    bool                     force_break{false};
    usize                    wildcard_line{0};
    std::vector<enumeration> enumerations;
    std::vector<cfg_group>   cfg_groups;
    while (!parser.peek_token_is(syntax::token_type_t::RBRACE) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        if (parser.peek_token_is(syntax::token_type_t::BUILTIN_CFG)) {
            if (cfg_group_targets_members(parser)) { break; } // handled by parse_members
            parser.advance();                                 // current == @cfg
            cfg_groups.emplace_back(TRY(parse_aggregate_cfg_group<enumeration>(
                parser, enumerations.size(), parse_enumeration)));
            if (parser.peek_token_is(syntax::token_type_t::COMMA)) { parser.advance(); }
            continue;
        }
        if (parser.get_peek_token().is_member_token()) { break; }

        if (parser.peek_token_is(syntax::token_type_t::UNDERSCORE)) {
            parser.advance();
            wildcard_line = parser.get_current_token().line;
            bool marker_comma{false};
            if (parser.peek_token_is(syntax::token_type_t::COMMA)) {
                parser.advance();
                marker_comma = true;
            }

            // The non exhaustive marker must be the final 'enumeration'
            if (parser.get_peek_token().is_member_token() ||
                parser.peek_token_is(syntax::token_type_t::RBRACE) ||
                parser.peek_token_is(syntax::token_type_t::BUILTIN_CFG)) {
                non_exhaustive = true;
                force_break |= marker_comma && parser.peek_token_is(syntax::token_type_t::RBRACE);
                break;
            }

            return make_syntax_err(
                "The underscore in non-exhaustive enums must be the last enumeration",
                syntax::error::ILLEGAL_NON_EXHAUSTIVE_ENUM,
                parser.get_current_token());
        }

        const auto doc_floor{parser.get_current_token().line};
        TRY(parser.expect_peek(syntax::token_type_t::IDENT));
        const identifier_handle ident{TRY(identifier_expr::parse(parser))};
        parser.attach_member_doc(ident, doc_floor);

        stdx::option<expr_handle> value;
        if (parser.peek_token_is(syntax::token_type_t::ASSIGN)) {
            parser.advance(2);
            value.emplace(TRY(parser.parse_expression()));
        }
        enumerations.emplace_back(ident, value);

        // No comma means that its the end or that there is a decl list starting
        const bool had_comma{parser.peek_token_is(syntax::token_type_t::COMMA)};
        if (had_comma) { parser.advance(); }
        // A trailing `///` is siphoned only now, on the name's line or the member's last
        parser.attach_member_doc(ident, doc_floor, parser.get_current_token().line);
        if (!had_comma) { break; }
        // A comma right before `}` is a trailing comma: keep one variant per line.
        force_break |= parser.peek_token_is(syntax::token_type_t::RBRACE);
    }

    std::vector<member_cfg_group> member_cfg_groups;
    std::vector<stmt_handle>      tests;
    auto members{TRY(parse_members(parser, start_token, member_cfg_groups, &tests))};
    TRY(parser.expect_body_end(start_token));

    // Validate here so that there aren't 3 errors spawning from an empty enum with decls
    if (!non_exhaustive && enumerations.empty() && cfg_groups.empty()) {
        return make_syntax_err("Enums must be declared with at least one enumeration",
                               syntax::error::EMPTY_ENUM,
                               start_token);
    }
    return parser.add_expr<enum_expr>(start_token,
                                      underlying,
                                      std::move(enumerations),
                                      std::move(cfg_groups),
                                      non_exhaustive,
                                      force_break,
                                      wildcard_line,
                                      std::move(members),
                                      std::move(member_cfg_groups),
                                      std::move(tests));
}

namespace {

[[nodiscard]] auto parse_capture_pattern(ast::parser& parser)
    -> stdx::result<capture_t, syntax::diagnostic>;
[[nodiscard]] auto parse_capture_mut(ast::parser& parser) -> stdx::result<bool, syntax::diagnostic>;
[[nodiscard]] auto wrap_captured_block(ast::parser&                   parser,
                                       const stdx::option<capture_t>& capture,
                                       block_handle                   block,
                                       bool                           is_comptime) -> block_handle;

} // namespace

auto for_loop_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    return parse(parser, false);
}

auto for_loop_expr::parse(ast::parser& parser, bool is_unrolled)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    // Iterables have to be surrounded by parentheses
    TRY(parser.expect_peek(syntax::token_type_t::LPAREN));
    if (parser.peek_token_is(syntax::token_type_t::RPAREN) ||
        parser.peek_token_is(syntax::token_type_t::END)) {
        return make_syntax_err("For loops must contain at least one iterable",
                               syntax::error::FOR_MISSING_ITERABLES,
                               start_token);
    }

    const auto               errors_before{parser.recovered_errors()};
    std::vector<expr_handle> iterables;
    bool                     iterables_force_break{false};
    {
        // Only an `unroll for`'s iterables are compile-time, its body runs at runtime
        const ast::parser::compile_time_scope cx_scope{parser, is_unrolled};
        while (!parser.peek_token_is(syntax::token_type_t::RPAREN) &&
               !parser.peek_token_is(syntax::token_type_t::END)) {
            parser.advance();

            const auto iterable{TRY(parser.parse_expression())};
            iterables.emplace_back(iterable);

            if (!parser.peek_token_is(syntax::token_type_t::RPAREN)) {
                if (parser.cuts_header(syntax::token_type_t::COMMA)) {
                    return parser.header_alone(
                        parser.peek_error(syntax::token_type_t::RPAREN), iterable, errors_before);
                }
                TRY(parser.expect_peek(syntax::token_type_t::COMMA));
                iterables_force_break = parser.peek_token_is(syntax::token_type_t::RPAREN);
            }
        }
    }

    TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    if (!parser.peek_token_is(syntax::token_type_t::BW_OR)) {
        syntax::diagnostic error{"For loops must contain the same number of captures iterables, "
                                 "which can be discarded with an underscore",
                                 syntax::error::FOR_ITERABLE_CAPTURE_MISMATCH,
                                 start_token};
        if (parser.cuts_header(syntax::token_type_t::BW_OR)) {
            return parser.header_alone(std::move(error), iterables.back(), errors_before);
        }
        return stdx::err{std::move(error)};
    }

    // Captures take on something similar to zig's capture syntax
    std::vector<capture_t> captures;
    bool                   captures_force_break{false};
    TRY(parser.expect_peek(syntax::token_type_t::BW_OR));
    while (!parser.peek_token_is(syntax::token_type_t::BW_OR) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        const auto holds_pattern{starts_destructure_pattern(parser)};
        parser.advance();
        if (holds_pattern) {
            captures.emplace_back(TRY(parse_capture_pattern(parser)));
        } else if (parser.current_token_is(syntax::token_type_t::UNDERSCORE)) {
            const auto discarded{parser.add_node<discardable_ident_handle, ast::discarded>(
                parser.get_current_token())};
            captures.emplace_back(type_modifier{}, discarded);
        } else {
            // Always check for a modifier and advance past it if present
            const bool          is_mut{TRY(parse_capture_mut(parser))};
            const type_modifier modifier{parser.get_current_token()};
            if (!modifier.is_value()) { parser.advance(); }

            const identifier_handle capture{TRY(identifier_expr::parse(parser))};
            captures.emplace_back<capture_t>(
                {.modifier = modifier, .payload = capture, .is_mut = is_mut});
        }

        if (!parser.peek_token_is(syntax::token_type_t::BW_OR)) {
            TRY(parser.expect_peek(syntax::token_type_t::COMMA));
            captures_force_break = parser.peek_token_is(syntax::token_type_t::BW_OR);
        }
    }
    TRY(parser.expect_peek(syntax::token_type_t::BW_OR));

    // `.await` after the captures takes each item of a stream as it comes
    bool is_await{false};
    if (parser.peek_token_is(syntax::token_type_t::DOT)) {
        parser.advance();
        TRY(parser.expect_peek(syntax::token_type_t::AWAIT));
        is_await = true;
        if (is_unrolled) {
            return make_syntax_err("A `for` loop with `.await` waits between passes, so it can't "
                                   "be unrolled",
                                   syntax::error::FOR_ITERABLE_CAPTURE_MISMATCH,
                                   start_token);
        }
    }

    // Loops must have a well formed block and may have an alternate in non-break cases
    if (parser.cuts_header(syntax::token_type_t::LBRACE)) {
        return parser.header_alone(
            parser.peek_error(syntax::token_type_t::LBRACE), iterables.back(), errors_before);
    }
    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));
    block_handle block{TRY(block_stmt::parse(parser))};
    for (const auto& capture : captures | std::views::reverse) {
        block = wrap_captured_block(parser, stdx::option<capture_t>{capture}, block, is_unrolled);
    }
    stdx::option<stmt_handle> non_break;
    if (is_unrolled) {
        if (parser.peek_token_is(syntax::token_type_t::ELSE)) {
            return make_syntax_err("`unroll for` cannot have an `else`/non-break clause",
                                   syntax::error::UNROLLED_LOOP_HAS_ELSE,
                                   parser.get_peek_token());
        }
    } else {
        // As `while`'s and `if`'s, the alternate leaves its semicolon to the enclosing context
        non_break = TRY(parser.try_parse_restricted_alternate(syntax::error::ILLEGAL_LOOP_NON_BREAK,
                                                              syntax::semicolon_behavior::ALLOWED));
    }

    // The number of captures must align with the number of iterables
    if (captures.size() != iterables.size()) {
        return make_syntax_err("The number of for loop captures must match the number of iterables",
                               syntax::error::FOR_ITERABLE_CAPTURE_MISMATCH,
                               start_token);
    }

    return parser.add_expr<for_loop_expr>(start_token,
                                          std::move(iterables),
                                          std::move(captures),
                                          block,
                                          non_break,
                                          iterables_force_break,
                                          captures_force_break,
                                          is_unrolled,
                                          is_await);
}

// Variadic must be handled first and should break the enclosing loop
auto try_parse_variadic_fn(ast::parser& parser) -> stdx::result<bool, syntax::diagnostic> {
    bool is_variadic{false};
    if (parser.peek_token_is(syntax::token_type_t::ELLIPSIS)) {
        parser.advance();
        is_variadic = true;
        if (!parser.peek_token_is(syntax::token_type_t::RPAREN)) {
            TRY(parser.expect_peek(syntax::token_type_t::COMMA));
        }
    }
    return is_variadic;
}

namespace {

// A `const` function's param read by a compile-time position binds at compile time
auto infer_comptime_params(ast::parser&                             parser,
                           const ast::parser::comptime_param_frame& frame,
                           std::vector<function_expr::parameter>&   parameters) -> void {
    if (!frame.infer) { return; }
    for (auto& param : parameters) {
        if (param.is_pack || !param.name.is<identifier_expr>()) { continue; }
        // A `T: type` param is already compile-time known
        if (param.spells_type()) { continue; }
        const auto name{parser.get_ast().get_as<identifier_expr>(param.name).name};
        const auto read{std::ranges::find(
            frame.compile_time_names, name, &ast::parser::compile_time_read::name)};
        if (read == frame.compile_time_names.end()) { continue; }
        param.is_comptime            = true;
        param.comptime_read          = read->at;
        param.comptime_read_in_const = read->in_const_initializer;
    }
}

// The emitter gives a written param its slot up front, so no earlier read sees the raw value
auto mark_written_params(ast::parser&                             parser,
                         const ast::parser::comptime_param_frame& frame,
                         std::vector<function_expr::parameter>&   parameters) -> void {
    for (auto& param : parameters) {
        if (!param.name.is<identifier_expr>()) { continue; }
        const auto name{parser.get_ast().get_as<identifier_expr>(param.name).name};
        param.is_written = std::ranges::contains(frame.written_names, name);
    }
}

} // namespace

namespace {

// `async` or `gen` before `fn`, which are names anywhere else
[[nodiscard]] auto kind_before_fn(const syntax::token_t& token, const syntax::token_t& next)
    -> stdx::option<function_kind> {
    if (token.type != syntax::token_type_t::IDENT || token.is_raw_identifier() ||
        next.type != syntax::token_type_t::FUNCTION) {
        return stdx::none;
    }
    if (token.slice == "async") { return function_kind::ASYNC; }
    if (token.slice == "gen") { return function_kind::GEN; }
    return stdx::none;
}

// Whether `async gen fn` starts at the current token
[[nodiscard]] auto async_gen_at(ast::parser& parser) -> bool {
    const auto& token{parser.get_current_token()};
    const auto& next{parser.get_peek_token()};
    if (token.type != syntax::token_type_t::IDENT || token.is_raw_identifier() ||
        token.slice != "async" || next.type != syntax::token_type_t::IDENT ||
        next.is_raw_identifier() || next.slice != "gen") {
        return false;
    }
    const ast::parser::transaction tx{parser};
    parser.advance();
    return parser.peek_token_is(syntax::token_type_t::FUNCTION);
}

// `move` right before a name, which is a name itself anywhere else
[[nodiscard]] auto move_at(const ast::parser& parser) -> bool {
    const auto& token{parser.get_current_token()};
    return token.type == syntax::token_type_t::IDENT && !token.is_raw_identifier() &&
           token.slice == "move" && parser.get_peek_token().type == syntax::token_type_t::IDENT;
}

// Whether the current token starts a `move mut x` capture
[[nodiscard]] auto move_mut_at(const ast::parser& parser) -> bool {
    const auto& token{parser.get_current_token()};
    return token.type == syntax::token_type_t::IDENT && !token.is_raw_identifier() &&
           token.slice == "move" && parser.get_peek_token().type == syntax::token_type_t::MUT;
}

// Whether a field of what was just read follows, not a method call or `.await`
[[nodiscard]] auto field_follows(ast::parser& parser) -> bool {
    using tt = syntax::token_type_t;
    if (!parser.peek_token_is(tt::DOT)) { return false; }
    const ast::parser::transaction tx{parser};
    parser.advance();
    if (parser.peek_token_is(tt::AWAIT)) { return false; }
    parser.advance();
    return !parser.peek_token_is(tt::LPAREN);
}

// The kind of `async fn`, `gen fn` or `async gen fn` starting at the current token
[[nodiscard]] auto kind_at(ast::parser& parser) -> stdx::option<function_kind> {
    if (async_gen_at(parser)) { return function_kind::ASYNC_GEN; }
    return kind_before_fn(parser.get_current_token(), parser.get_peek_token());
}

// `async fn`, `gen fn` or `async gen fn`, with its first keyword current
[[nodiscard]] auto parse_kinded_function_expr(ast::parser& parser, function_kind kind)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    if (kind == function_kind::ASYNC_GEN) { parser.advance(); } // current == gen
    parser.advance();                                           // current == fn
    const auto fn{TRY(function_expr::parse(parser))};
    parser.get_ast().get_as_mut<function_expr>(*fn).kind = kind;
    return fn;
}

// Whether `async fn`, `gen fn` or `async gen fn` comes next
[[nodiscard]] auto kinded_function_ahead(ast::parser& parser) -> bool {
    const ast::parser::transaction tx{parser};
    parser.advance();
    return kind_at(parser).has_value();
}

} // namespace

auto parse_attributed_function_expr(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    using tt = syntax::token_type_t;
    auto        attributes{TRY(parse_attribute_list(parser))};
    const auto& next{parser.get_peek_token()};
    if (next.type != tt::FUNCTION && !kinded_function_ahead(parser)) {
        return make_syntax_err("An attribute list in expression position must precede a function "
                               "literal",
                               syntax::error::MISPLACED_ATTRIBUTES,
                               next);
    }
    parser.advance();
    const auto parse_fn{*ast::parser::get_prefix_fn_opt(parser.get_current_token().type)};
    const auto fn{TRY(parse_fn(parser))};

    auto& fn_node{parser.get_ast().get_as_mut<function_expr>(*fn)};
    if (fn_node.is_type_expr) {
        return make_syntax_err("Attributes apply to function definitions, not function types",
                               syntax::error::MISPLACED_ATTRIBUTES,
                               parser.get_span_of(*fn));
    }
    fn_node.attributes.emplace(std::move(attributes));
    return fn;
}

// Optional `callconv(.ident)` between the parameter list and the return-type colon.
[[nodiscard]] auto try_parse_callconv(ast::parser& parser)
    -> stdx::result<calling_convention, syntax::diagnostic> {
    if (!parser.peek_token_is(syntax::token_type_t::CALLCONV)) { return calling_convention::AUTO; }
    parser.advance();
    TRY(parser.expect_peek(syntax::token_type_t::LPAREN));
    TRY(parser.expect_peek(syntax::token_type_t::DOT));
    // `auto` is a keyword, but `.auto` still names the convention
    if (parser.peek_token_is(syntax::token_type_t::AUTO_TYPE)) {
        parser.advance();
        TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
        return calling_convention::AUTO;
    }
    TRY(parser.expect_peek(syntax::token_type_t::IDENT));
    const auto name_token{parser.get_current_token()};
    const auto conv{calling_convention_from_name(name_token.slice)};
    if (!conv) {
        return make_syntax_err(fmt::format("Unknown calling convention '.{}'", name_token.slice),
                               syntax::error::ILLEGAL_DECL_MODIFIERS,
                               name_token);
    }
    TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    return *conv;
}

auto parse_function_header(ast::parser& parser)
    -> stdx::result<function_header, syntax::diagnostic> {
    TRY(parser.expect_peek(syntax::token_type_t::LPAREN));
    const auto lparen_line{parser.get_current_token().line};

    function_header header;
    auto&           self{header.self};
    auto&           parameters{header.parameters};
    auto&           impl_bounds{header.impl_bounds};
    auto&           variadic{header.variadic};
    auto&           params_force_break{header.params_force_break}; // trailing comma in `fn(...)`
    if (parser.peek_token_is(syntax::token_type_t::RPAREN)) {
        parser.advance();
    } else if (TRY(try_parse_variadic_fn(parser))) {
        variadic = true;
        TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    } else {
        // The 'self' parameter can be a value type, ref, or mutable ref
        parser.advance();
        const auto modifier_start{parser.get_current_token()};
        auto       self_modifier{TRY(type_modifier::parse(parser, modifier_start))};
        if (self_modifier.is_volatile()) {
            return make_syntax_err(
                "Self parameters cannot be marked volatile; they must be values, refs, or pointers",
                syntax::error::ILLEGAL_SELF_PARAMETER_MODIFIER,
                modifier_start);
        }

        // `&'a self`, `&'a mut self`
        stdx::option<region_name> self_region;
        if (modifier_start.type == syntax::token_type_t::BW_AND &&
            parser.peek_token_is(syntax::token_type_t::REGION)) {
            self_region = TRY(parse_region(parser));
            if (parser.peek_token_is(syntax::token_type_t::MUT)) {
                parser.advance();
                self_modifier = type_modifier{type_modifier::modifier::MUT_REF};
                if (parser.peek_token_is(syntax::token_type_t::QUESTION)) {
                    parser.advance();
                    self_modifier = type_modifier{type_modifier::modifier::POLY_REF};
                }
            }
        }

        if (self_modifier.is_value() && (parser.peek_token_is(syntax::token_type_t::COMMA) ||
                                         parser.peek_token_is(syntax::token_type_t::RPAREN))) {
            const identifier_handle ident{TRY(identifier_expr::parse(parser))};
            self.emplace(self_modifier, ident);

            // Still end on a comma
            if (!parser.peek_token_is(syntax::token_type_t::RPAREN)) {
                TRY(parser.expect_peek(syntax::token_type_t::COMMA));
            }
        } else if (!self_modifier.is_value() && parser.peek_token_is(syntax::token_type_t::IDENT)) {
            // Move up to the ident before parsing it
            parser.advance();
            const identifier_handle ident{TRY(identifier_expr::parse(parser))};
            self.emplace(self_modifier, ident, self_region);

            // Move to the comma if present
            if (!parser.peek_token_is(syntax::token_type_t::RPAREN)) {
                TRY(parser.expect_peek(syntax::token_type_t::COMMA));
            }
        } else if (!self_modifier.is_value()) {
            // `fn(&)` would otherwise lose its modifier along with the missing name
            return make_syntax_err("A `&` or `^` self parameter needs a name, like `&self`",
                                   syntax::error::ILLEGAL_SELF_PARAMETER_MODIFIER,
                                   modifier_start);
        }

        if (self) { parser.attach_member_doc(self->name, lparen_line); }

        // A param's `///` lines sit below the `(` or the previous param's comma
        auto       doc_floor{self ? parser.get_current_token().line : lparen_line};
        const auto attach_param_doc{[&](const discardable_ident_handle& name, usize end_line = 0) {
            if (name.is<identifier_expr>()) {
                parser.attach_member_doc(identifier_handle{name}, doc_floor, end_line);
            }
        }};

        // The loop starts either on an LPAREN or COMMA
        bool                      first{true};
        stdx::option<expr_handle> first_default;
        while (!parser.peek_token_is(syntax::token_type_t::RPAREN) &&
               !parser.peek_token_is(syntax::token_type_t::END)) {
            // Skip only for the first param with no self: current already sits on its name
            if ((!first || self) && TRY(try_parse_variadic_fn(parser))) {
                variadic = true;
                break;
            }

            // If there was no self parameter then we can't advance on the first pass
            if (!first || self) { parser.advance(); }

            // A parameter's own attributes come ahead of everything else it has
            stdx::option<attribute_list> attributes;
            if (parser.current_token_is(syntax::token_type_t::AT_LBRACKET)) {
                const auto open{parser.get_current_token()};
                attributes.emplace(TRY(parse_attribute_list(parser)));
                for (const auto& item : attributes->items) {
                    const auto& spec{attribute_spec_of(item.kind)};
                    if (static_cast<bool>(spec.targets & attribute_target::PARAM)) { continue; }
                    return make_syntax_err(
                        fmt::format("Attribute '{}' can't be written on a parameter", spec.name),
                        syntax::error::MISPLACED_ATTRIBUTES,
                        open);
                }
                parser.advance();
            }

            bool is_comptime{false};
            if (parser.current_token_is(syntax::token_type_t::COMPTIME)) {
                is_comptime = true;
                parser.advance();
            }

            stdx::option<expr_handle> default_value;
            const auto name{parser.current_token_is(syntax::token_type_t::UNDERSCORE)
                                ? parser.add_node<discardable_ident_handle, ast::discarded>(
                                      parser.get_current_token())
                                : discardable_ident_handle{TRY(identifier_expr::parse(parser))}};

            // An untyped pack (`rest...`) has no `: Type` at all; check before requiring one.
            bool                           is_pack{false};
            stdx::option<explicit_type_id> param_explicit_type;
            if (parser.peek_token_is(syntax::token_type_t::ELLIPSIS)) {
                parser.advance();
                is_pack = true;
            } else {
                const auto [param_type, initialized]{TRY([&] {
                    const ast::parser::impl_sugar_scope impl_sugar{parser};
                    return explicit_type::parse_opt_init(parser);
                }())};
                if (!param_type) {
                    return make_syntax_err("Function parameters must be explicitly typed",
                                           syntax::error::MISSING_EXPLICIT_TYPE,
                                           parser.get_current_token());
                }
                if (initialized) {
                    default_value.emplace(TRY(parser.parse_expression()));
                } else if (first_default && !parser.peek_token_is(syntax::token_type_t::ELLIPSIS)) {
                    return make_syntax_err(
                        "A parameter after one with a default value needs a default value too",
                        syntax::error::FN_PARAMETER_DEFAULT_NOT_TRAILING,
                        parser.get_span_of(*param_type));
                }

                param_explicit_type = *param_type;
                if (param_type->is<identifier_expr>() &&
                    (param_type->get_token_type() == syntax::token_type_t::NORETURN))
                // noreturn is not allowed for parameters
                {
                    return make_syntax_err("Function parameter types may not be marked `noreturn`",
                                           syntax::error::FN_PARAMETER_IS_NORETURN,
                                           parser.get_span_of(*param_type));
                }

                if (auto bound{parser.take_pending_impl_bound()}) {
                    impl_bounds.emplace_back(function_expr::impl_bound{
                        .param_index = static_cast<u32>(parameters.size()),
                        .interfaces  = std::move(bound->interfaces),
                        .regions     = std::move(bound->regions),
                    });
                }

                // `r: T...` and `rest: impl I...`: the pack marker follows the type
                if (!initialized && parser.peek_token_is(syntax::token_type_t::ELLIPSIS)) {
                    parser.advance();
                    is_pack = true;
                }
            }

            if (default_value && is_pack) {
                return make_syntax_err("A parameter pack cannot have a default value",
                                       syntax::error::FN_PARAMETER_HAS_DEFAULT_VALUE,
                                       parser.get_span_of(**default_value));
            }
            if (default_value && !first_default) { first_default.emplace(*default_value); }
            const bool type_param{
                // A pack of types binds its values like any `comptime` pack
                !is_pack && param_explicit_type && param_explicit_type->get_modifier().is_value() &&
                // `comptime T: type` is spelled out for consistency, but a `type` binds through
                param_explicit_type->get_token_type() == syntax::token_type_t::TYPE_TYPE};
            // An untyped number only exists at compile time
            const bool untyped_param{
                param_explicit_type && param_explicit_type->get_modifier().is_value() &&
                (param_explicit_type->get_token_type() == syntax::token_type_t::COMPTIME_INT_TYPE ||
                 param_explicit_type->get_token_type() ==
                     syntax::token_type_t::COMPTIME_FLOAT_TYPE)};
            auto& param{parameters.emplace_back(name,
                                                param_explicit_type,
                                                (is_comptime || untyped_param) && !type_param,
                                                is_pack,
                                                is_comptime)};
            param.default_value = default_value;
            param.attributes    = std::move(attributes);
            attach_param_doc(name);
            if (!parser.peek_token_is(syntax::token_type_t::RPAREN)) {
                TRY(parser.expect_peek(syntax::token_type_t::COMMA));
                // A trailing `///` is siphoned only now, on the name's line or the param's last
                attach_param_doc(name, parser.get_current_token().line);
                doc_floor = parser.get_current_token().line;
                // A comma immediately before `)` is a trailing comma: keep one param per line.
                params_force_break = parser.peek_token_is(syntax::token_type_t::RPAREN);
                if (is_pack && !params_force_break) {
                    return make_syntax_err("A parameter pack must be the last parameter",
                                           syntax::error::PACK_PARAM_NOT_LAST,
                                           parser.get_current_token());
                }
            }
            first = false;
        }
        TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    }

    return header;
}

namespace {

struct capture_clause {
    std::vector<closure_capture> captures;
    bool                         force_break{false};
};

// `|x, mut y, &z, &mut w, n = e|`, starting with the current token on the opening `|`
[[nodiscard]] auto parse_capture_clause(ast::parser& parser)
    -> stdx::result<capture_clause, syntax::diagnostic> {
    const auto     open{parser.get_current_token()};
    capture_clause clause;
    if (parser.peek_token_is(syntax::token_type_t::BW_OR)) {
        return make_syntax_err("A capture clause lists at least one capture; leave it out instead",
                               syntax::error::ILLEGAL_CLOSURE_CAPTURE,
                               open);
    }

    while (true) {
        parser.advance();
        auto how{closure_capture::mode::COPY};
        switch (parser.get_current_token().type) {
        case syntax::token_type_t::MUT:     how = closure_capture::mode::OWNED; break;
        case syntax::token_type_t::BW_AND:  how = closure_capture::mode::SHARED; break;
        case syntax::token_type_t::AND_MUT: how = closure_capture::mode::SHARED_MUT; break;
        default:
            if (move_at(parser)) { how = closure_capture::mode::MOVE; }
            if (move_mut_at(parser)) {
                how = closure_capture::mode::MOVE_OWNED;
                parser.advance();
            }
            break;
        }
        if (how != closure_capture::mode::COPY) { parser.advance(); }
        closure_capture entry{.how = how, .name = TRY(identifier_expr::parse(parser))};

        // An init capture copies a value it computes, which has no place to share
        if (parser.peek_token_is(syntax::token_type_t::ASSIGN)) {
            if (entry.how == closure_capture::mode::MOVE ||
                entry.how == closure_capture::mode::MOVE_OWNED) {
                return make_syntax_err("A capture given a value already owns it, so it needs no "
                                       "`move`; write `name = value` or `mut name = value`",
                                       syntax::error::ILLEGAL_CLOSURE_CAPTURE,
                                       parser.get_peek_token());
            }
            if (entry.how == closure_capture::mode::SHARED ||
                entry.how == closure_capture::mode::SHARED_MUT) {
                return make_syntax_err("A capture given a value copies it, so it can't be `&` or "
                                       "`&mut`; write `name = value` or `mut name = value`",
                                       syntax::error::ILLEGAL_CLOSURE_CAPTURE,
                                       parser.get_peek_token());
            }
            parser.advance();
            parser.advance();
            entry.init.emplace(TRY(parser.parse_expression(syntax::bind_precedence::BITWISE_OR)));
        }
        clause.captures.emplace_back(entry);

        if (!parser.peek_token_is(syntax::token_type_t::COMMA)) { break; }
        parser.advance();
        if (parser.peek_token_is(syntax::token_type_t::BW_OR)) {
            clause.force_break = true;
            break;
        }
    }
    TRY(parser.expect_peek(syntax::token_type_t::BW_OR));
    return clause;
}

} // namespace

auto function_expr::parse(ast::parser& parser, bool is_extern)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto                        start_token{parser.get_current_token()};
    const bool                        signature_defaults{parser.take_signature_defaults()};
    const ast::parser::checkpoint     fn_start{parser};
    const ast::parser::function_scope fn_scope{parser};
    auto                              region_params{TRY(try_parse_region_params(parser))};
    auto [self, parameters, impl_bounds, variadic, params_force_break]{
        TRY(parse_function_header(parser))};

    const bool has_explicit_conv{parser.peek_token_is(syntax::token_type_t::CALLCONV)};
    const auto conv{TRY(try_parse_callconv(parser))};
    TRY(parser.expect_peek(syntax::token_type_t::COLON));
    // A `fn(...): R` return type leaves the following `{` for this literal's own body
    const auto return_type{TRY([&] {
        const ast::parser::impl_sugar_scope impl_sugar{parser};
        return explicit_type::parse(parser, true);
    }())};
    // An `impl` return is `auto` with a bound, which next fn mustn't take for a parameter's
    auto return_bound{parser.take_pending_impl_bound().value_or(ast::parser::impl_requirement{})};

    if (is_extern && parser.peek_token_is(syntax::token_type_t::LBRACE)) {
        return make_syntax_err("`extern fn(...)` names a function pointer type and cannot have a "
                               "body",
                               syntax::error::EXPLICIT_FN_TYPE_HAS_BODY,
                               start_token);
    }

    const bool has_defaults{
        std::ranges::any_of(parameters, [](const auto& p) { return p.default_value.has_value(); })};

    // A `where` clause is checked where the function is instantiated, which needs a body
    std::vector<where_item> where_clause;
    if (parser.peek_token_is(syntax::token_type_t::WHERE)) {
        const auto where_token{parser.get_peek_token()};
        where_clause = TRY(parse_where_clause(parser));
        // What only bounds regions tells a method's callers what it asks, with no body to check
        const bool bounds_regions{std::ranges::all_of(where_clause, [](const where_item& item) {
            return !item.condition && item.interfaces.empty() && !item.regions.empty();
        })};
        if (!(signature_defaults && bounds_regions) &&
            !parser.peek_token_is(syntax::token_type_t::LBRACE) &&
            !parser.peek_token_is(syntax::token_type_t::BW_OR)) {
            return make_syntax_err("A `where` clause belongs to a function with a body; a function "
                                   "type or an `extern` function has no instantiation to check, "
                                   "and a required interface method may only bound regions",
                                   syntax::error::MISPLACED_WHERE,
                                   where_token);
        }
    }

    // A capture clause names how the body takes what it lists, so a body must follow
    capture_clause clause;
    if (parser.peek_token_is(syntax::token_type_t::BW_OR)) {
        parser.advance();
        clause = TRY(parse_capture_clause(parser));
        if (!parser.peek_token_is(syntax::token_type_t::LBRACE)) {
            return make_syntax_err("A capture clause belongs to a function with a body; expected "
                                   "'{' after it",
                                   syntax::error::ILLEGAL_CLOSURE_CAPTURE,
                                   parser.get_peek_token());
        }
    }

    // No body: `fn(params): ret` is a function*type value
    if (!parser.peek_token_is(syntax::token_type_t::LBRACE)) {
        for (const auto& param : parameters) {
            // A function type has no declaration to keep defaults on, except an interface method
            if (param.default_value && !signature_defaults) {
                return make_syntax_err("Only a function with a body or an interface method "
                                       "signature can give a parameter a default value",
                                       syntax::error::FN_PARAMETER_HAS_DEFAULT_VALUE,
                                       parser.get_span_of(**param.default_value));
            }
            if (param.name.is<ast::discarded>()) {
                return make_syntax_err("Function type parameter names cannot be discarded; a "
                                       "parameter name is required",
                                       syntax::error::FN_TYPE_PARAMETER_DISCARDED,
                                       parser.get_span_of(*param.name));
            }
        }
        const auto signature{parser.add_expr<function_expr>(start_token,
                                                            self,
                                                            std::move(parameters),
                                                            return_type,
                                                            stdx::none,
                                                            variadic,
                                                            true,
                                                            params_force_break,
                                                            conv,
                                                            has_explicit_conv,
                                                            is_extern,
                                                            std::move(impl_bounds))};
        auto&      written{parser.get_ast().get_as_mut<function_expr>(*signature)};
        written.return_bound   = std::move(return_bound.interfaces);
        written.return_regions = std::move(return_bound.regions);
        written.region_params  = std::move(region_params);
        written.where_clause   = std::move(where_clause);
        if (has_defaults) { parser.note_defaulted_function(*signature, fn_start); }
        return signature;
    }

    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));
    const block_handle body{TRY(block_stmt::parse(parser))};
    infer_comptime_params(parser, fn_scope.frame(), parameters);
    mark_written_params(parser, fn_scope.frame(), parameters);
    const auto fn{parser.add_expr<function_expr>(start_token,
                                                 self,
                                                 std::move(parameters),
                                                 return_type,
                                                 body,
                                                 variadic,
                                                 false,
                                                 params_force_break,
                                                 conv,
                                                 has_explicit_conv,
                                                 false,
                                                 std::move(impl_bounds))};
    if (!clause.captures.empty()) {
        auto& literal{parser.get_ast().get_as_mut<function_expr>(*fn)};
        literal.captures             = std::move(clause.captures);
        literal.captures_force_break = clause.force_break;
    }
    auto& literal{parser.get_ast().get_as_mut<function_expr>(*fn)};
    literal.where_clause   = std::move(where_clause);
    literal.return_bound   = std::move(return_bound.interfaces);
    literal.return_regions = std::move(return_bound.regions);
    literal.region_params  = std::move(region_params);
    if (has_defaults) { parser.note_defaulted_function(*fn, fn_start); }
    return fn;
}

auto parse_where_clause(ast::parser& parser)
    -> stdx::result<std::vector<where_item>, syntax::diagnostic> {
    using tt = syntax::token_type_t;
    parser.advance(); // current == where
    std::vector<where_item> items;
    do {
        if (!items.empty()) { parser.advance(); } // current == ,

        // `(condition)`: any compile-time `bool`
        if (parser.peek_token_is(tt::LPAREN)) {
            parser.advance(); // current == (
            parser.advance();
            const auto condition{TRY(parser.parse_expression())};
            TRY(parser.expect_peek(tt::RPAREN));
            items.emplace_back(where_item{.condition = condition});
            continue;
        }

        // `'f: 'ev`, a region of the enclosing type and what it outlives
        if (parser.peek_token_is(tt::REGION)) {
            where_item item{.region = TRY(parse_region(parser))};
            TRY(parser.expect_peek(tt::COLON));
            do {
                if (!item.regions.empty()) { parser.advance(); } // current == +
                item.regions.emplace_back(TRY(parse_region(parser)));
            } while (parser.peek_token_is(tt::PLUS));
            items.emplace_back(std::move(item));
            continue;
        }

        // `Type: A + B`, where a type written as an expression, like `@TypeOf(x)`, ends at the `:`
        where_item item{.subject = TRY([&] {
                            const ast::parser::colon_ends_scope colon_ends{parser};
                            return explicit_type::parse(parser);
                        }())};
        // `Ts...: I` bounds every element of the pack `Ts`
        if (parser.peek_token_is(tt::ELLIPSIS)) {
            parser.advance();
            item.each = true;
        }
        TRY(parser.expect_peek(tt::COLON));
        do {
            if (!item.interfaces.empty() || !item.regions.empty()) {
                parser.advance(); // current == +
            }
            if (parser.peek_token_is(tt::REGION)) {
                item.regions.emplace_back(TRY(parse_region(parser)));
            } else {
                item.interfaces.emplace_back(TRY(parse_interface_bound(parser)));
            }
        } while (parser.peek_token_is(tt::PLUS));
        items.emplace_back(std::move(item));
    } while (parser.peek_token_is(tt::COMMA));
    return items;
}

auto grouped_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const ast::parser::pattern_scope plain_scope{parser, false};
    parser.advance();
    const auto inner{TRY(parser.parse_expression())};
    TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    parser.mark_parenthesized(*inner);
    return inner;
}

auto parse_identifier_reference(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    if (const auto kind{kind_at(parser)}) { return parse_kinded_function_expr(parser, *kind); }
    if (move_at(parser)) { return move_expr::parse(parser); }
    const auto ident{TRY(identifier_expr::parse(parser))};
    parser.note_identifier_reference(parser.get_ast().get_as<identifier_expr>(ident).name, ident);
    return ident;
}

auto identifier_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    if (!start_token.is_valid_ident()) {
        return make_syntax_err(fmt::format("Expected an identifier, found '{}'", start_token.slice),
                               syntax::error::ILLEGAL_IDENTIFIER,
                               start_token);
    }

    if (start_token.is_raw_identifier()) {
        const auto decoded{start_token.materialize_raw_identifier()};
        if (decoded.empty()) {
            return make_syntax_err("A raw identifier cannot be empty",
                                   syntax::error::EMPTY_RAW_IDENTIFIER,
                                   start_token);
        }
        return parser.add_expr<identifier_expr>(start_token, parser.get_ast().intern(decoded));
    }

    return parser.add_expr<identifier_expr>(start_token,
                                            parser.get_ast().intern(start_token.slice));
}

namespace {

struct pattern_path_step {
    std::string_view member;  // The name bound by the pattern
    stdx::opt_size   element; // How to reach the name from the whole
    bool             variant{false};
};

struct bound_name {
    capture_t                      capture;
    std::vector<pattern_path_step> path;
};

auto collect_bound_names(const AST&                      ast,
                         ast::node_id                    pattern,
                         std::vector<pattern_path_step>& path,
                         std::vector<bound_name>&        out) -> void {
    if (const auto capture{ast.get_as_opt<capture_pattern_expr>(pattern)}) {
        if (capture->capture.payload.is<identifier_expr>()) {
            out.emplace_back(capture->capture, path);
        }
        return;
    }
    if (const auto bound{ast.get_as_opt<bound_pattern_expr>(pattern)}) {
        collect_bound_names(ast, *bound->pattern, path, out);
        if (bound->capture.payload.is<identifier_expr>()) {
            out.emplace_back(bound->capture, path);
        }
        return;
    }
    if (const auto init{ast.get_as_opt<initializer_expr>(pattern)}) {
        for (usize i{0}; i < init->initializers.size(); ++i) {
            const auto& entry{init->initializers[i]};
            if (entry.member) {
                const auto& access{ast.get_as<implicit_access_expr>(*entry.member)};
                path.emplace_back(ast.get_as<identifier_expr>(access.member).name, stdx::none);
            } else {
                path.emplace_back(std::string_view{}, i);
            }
            collect_bound_names(ast, *entry.value, path, out);
            path.pop_back();
        }
        return;
    }
    if (const auto call{ast.get_as_opt<call_expr>(pattern)}) {
        const auto implicit{ast.get_as_opt<implicit_access_expr>(call->function)};
        const auto dot{ast.get_as_opt<dot_expr>(call->function)};
        if ((!implicit && !dot) || call->arguments.size() != 1) { return; }
        const auto arg{call->arguments.front().template as_opt<expr_handle>()};
        if (!arg) { return; }
        const auto& member{implicit ? implicit->member : dot->member};
        path.emplace_back(ast.get_as<identifier_expr>(member).name, stdx::none, true);
        collect_bound_names(ast, **arg, path, out);
        path.pop_back();
    }
}

[[nodiscard]] auto bound_names_of(const AST& ast, ast::node_id pattern) -> std::vector<bound_name> {
    std::vector<bound_name>        names;
    std::vector<pattern_path_step> path;
    collect_bound_names(ast, pattern, path, names);
    return names;
}

// A name, or a chain of fields off one: a place that's safe to spell more than once
[[nodiscard]] auto is_plain_field_chain(const AST& ast, ast::node_id id) -> bool {
    if (ast.get_as_opt<identifier_expr>(id)) { return true; }
    const auto dot{ast.get_as_opt<dot_expr>(id)};
    return dot && is_plain_field_chain(ast, *dot->object);
}

// A fresh copy of `root`, whose nodes another expression can own
[[nodiscard]] auto clone_field_chain(ast::parser& parser, ast::node_id root, source_location loc)
    -> expr_handle {
    const auto tag{parser.get_current_token()};
    if (const auto ident{parser.get_ast().get_as_opt<identifier_expr>(root)}) {
        const auto name{ident->name};
        const auto copy{parser.add_written_identifier(loc, name)};
        parser.note_identifier_reference(name, copy);
        return copy;
    }
    const auto&             dot{parser.get_ast().get_as<dot_expr>(root)};
    const auto              object{*dot.object};
    const auto              member{parser.get_ast().get_as<identifier_expr>(dot.member).name};
    const auto              object_copy{clone_field_chain(parser, object, loc)};
    const identifier_handle member_copy{parser.add_written_identifier(loc, member)};
    return parser.add_expr<dot_expr>(loc, tag, object_copy, member_copy);
}

// The expression `root.path` for a name a pattern binds
[[nodiscard]] auto make_path_access(ast::parser& parser, ast::node_id root, const bound_name& name)
    -> expr_handle {
    const auto loc{parser.get_location_of(*name.capture.payload)};
    const auto tag{parser.get_current_token()};
    auto&      ast{parser.get_ast()};
    auto       access{clone_field_chain(parser, root, loc)};
    // What goes wrong with a step is shown at the name it is taken for
    const auto            written{ast.get_as<identifier_expr>(*name.capture.payload).name};
    const syntax::token_t end{syntax::token_type_t::IDENT, written, loc.line, loc.column};
    for (const auto& step : name.path) {
        if (step.element) {
            const auto digits{ast.intern(fmt::to_string(*step.element))};
            const auto index{
                parser.add_expr<int_literal_expr>(loc,
                                                  tag,
                                                  int_literal_expr{
                                                      .value     = static_cast<u128>(*step.element),
                                                      .width     = stdx::none,
                                                      .is_signed = false,
                                                      .is_size   = false,
                                                      .base      = syntax::numeric_base::DECIMAL,
                                                      .spelling  = digits,
                                                  })};
            access = expr_handle{ast.add_node(loc, tag, end, index_expr{access, index, true})};
        } else {
            const identifier_handle member{parser.add_written_identifier(loc, step.member)};
            const bool              nested{&step != &name.path.back()};
            access = expr_handle{
                ast.add_node(loc, tag, end, dot_expr{access, member, step.variant, true, nested})};
        }
    }
    return access;
}

// `&place` / `^mut place`, spelled by the modifier of a capture that wants that view
[[nodiscard]] auto
make_view_of(ast::parser& parser, const type_modifier& modifier, expr_handle place) -> expr_handle {
    const auto loc{parser.get_location_of(*place)};
    auto       tag{parser.get_current_token()};
    if (modifier.is_ptr()) {
        tag.type = modifier.is_poly_ptr()      ? syntax::token_type_t::CARET_MUT_POLY
                   : modifier.is_mutable_ptr() ? syntax::token_type_t::CARET_MUT
                                               : syntax::token_type_t::CARET;
        return parser.add_expr<address_of_expr>(loc, tag, place);
    }
    tag.type = modifier.is_poly_ref()      ? syntax::token_type_t::AND_MUT_POLY
               : modifier.is_mutable_ref() ? syntax::token_type_t::AND_MUT
                                           : syntax::token_type_t::BW_AND;
    return parser.add_expr<reference_expr>(loc, tag, place);
}

// A binding's `else` arm: `_`, or its capture's pattern, a bare `|e|` binding the whole value
[[nodiscard]] auto otherwise_pattern(ast::parser&                   parser,
                                     const stdx::option<capture_t>& capture,
                                     const syntax::token_t&         tag) -> match_pattern_handle {
    if (!capture) {
        return match_pattern_handle{
            *parser.add_node<discardable_ident_handle, ast::discarded>(tag)};
    }
    if (capture->pattern) { return *capture->pattern; }
    return match_pattern_handle{*parser.add_expr<capture_pattern_expr>(tag, *capture, false)};
}

// `match (whole) { pattern => body, [else_pattern => otherwise] }`, standing for a binding
[[nodiscard]] auto make_binding_match(ast::parser&                   parser,
                                      ast::node_id                   whole,
                                      match_pattern_handle           pattern,
                                      stmt_handle                    body,
                                      stdx::option<stmt_handle>      otherwise,
                                      const stdx::option<capture_t>& else_capture,
                                      bool                           is_comptime,
                                      bool                           is_capture) -> expr_handle {
    const auto loc{parser.get_location_of(*pattern)};
    const auto tag{parser.get_current_token()};

    std::vector<match_expr::arm> arms;
    arms.emplace_back(
        std::vector<match_pattern_handle>{pattern}, body, false, stdx::option<expr_handle>{});
    stdx::opt_size catch_all;
    if (otherwise) {
        arms.emplace_back(
            std::vector<match_pattern_handle>{otherwise_pattern(parser, else_capture, tag)},
            *otherwise,
            false,
            stdx::option<expr_handle>{});
        // Only a pattern can miss, so what the `else` binds whole catches everything left
        if (!else_capture || !else_capture->pattern) { catch_all.emplace(1); }
    }
    const auto matcher{clone_field_chain(parser, whole, loc)};
    return parser.add_expr<match_expr>(
        loc, tag, matcher, std::move(arms), catch_all, is_comptime, false, true, is_capture);
}

[[nodiscard]] auto is_place_shaped(expr_handle value) noexcept -> bool {
    return value.is<identifier_expr>() || value.is<dot_expr>() || value.is<index_expr>() ||
           value.is<dereference_expr>();
}

} // namespace

auto starts_destructure_pattern(ast::parser& parser) -> bool {
    if (parser.peek_token_is(syntax::token_type_t::DOT)) { return true; }
    if (!parser.peek_token_is(syntax::token_type_t::IDENT)) { return false; }
    const ast::parser::transaction tx{parser};
    parser.advance();
    if (parser.peek_token_is(syntax::token_type_t::DOT) ||
        parser.peek_token_is(syntax::token_type_t::LPAREN)) {
        return true;
    }
    if (!parser.peek_token_is(syntax::token_type_t::LBRACE)) { return false; }

    // `Point{ .x = ...` is a pattern, while `|i { a; }` is a capture missing its closing bar
    parser.advance();
    return parser.peek_token_is(syntax::token_type_t::DOT) ||
           parser.peek_token_is(syntax::token_type_t::BW_OR) ||
           parser.peek_token_is(syntax::token_type_t::UNDERSCORE);
}

auto parse_taken_names(ast::parser& parser)
    -> stdx::result<match_pattern_handle, syntax::diagnostic> {
    parser.advance();
    const auto at{parser.get_current_token()};
    const auto parsed{[&] {
        const ast::parser::pattern_scope pattern_scope{parser, true};
        return parser.parse_expression(syntax::bind_precedence::ASSIGNMENT);
    }()};
    if (!parsed) { return stdx::err{parsed.error()}; }
    const auto& ast{parser.get_ast()};
    const auto  list{ast.get_as_opt<initializer_expr>(**parsed)};
    if (!list || list->object_type || list->initializers.empty()) {
        return make_syntax_err("An import's names are listed as `.{ .|A|, .|B| }`",
                               syntax::error::ILLEGAL_MATCH_PATTERN,
                               at);
    }
    const auto names{bound_names_of(ast, **parsed)};
    if (std::ranges::any_of(names, [](const bound_name& n) {
            const auto& how{n.capture.modifier};
            return n.capture.is_mut || how.is_ref() || how.is_ptr();
        })) {
        return make_syntax_err(
            "An import binds constants, so its captures can't be `mut` or take a "
            "reference or pointer",
            syntax::error::ILLEGAL_CAPTURE,
            at);
    }
    return match_pattern_handle{**parsed};
}

auto declare_taken_names(ast::parser&                        parser,
                         const syntax::token_t&              start,
                         match_pattern_handle                taken,
                         identifier_handle                   imported,
                         decl_modifiers                      access,
                         const stdx::option<attribute_list>& attributes) -> void {
    // What says when the import is there says it of its names too
    stdx::option<attribute_list> gates;
    for (const auto& item : attributes ? attributes->items : std::vector<attribute>{}) {
        if (item.kind != attribute_kind::CFG && item.kind != attribute_kind::TESTING) { continue; }
        if (!gates) { gates.emplace(); }
        gates->items.emplace_back(item);
    }

    auto&      ast{parser.get_ast()};
    const auto body{parser.add_stmt<block_stmt>(start, block_stmt::statements_t{}, false)};
    const auto check{
        make_binding_match(parser, *imported, taken, body, stdx::none, stdx::none, true, false)};
    if (parser.in_function_body()) {
        parser.queue_synthesized(parser.add_stmt<expr_stmt>(start, check, true));
    } else {
        parser.queue_synthesized(parser.add_stmt<discard_stmt>(start, check, gates));
    }
    for (const auto& name : bound_names_of(ast, *taken)) {
        const auto              loc{parser.get_location_of(*name.capture.payload)};
        const auto              written{ast.get_as<identifier_expr>(*name.capture.payload).name};
        const identifier_handle bound{parser.add_written_identifier(loc, written, written)};
        const auto              value{make_path_access(parser, *imported, name)};
        parser.queue_synthesized(
            parser.add_node<stmt_handle, decl_stmt>(loc,
                                                    start,
                                                    bound,
                                                    stdx::option<explicit_type_id>{},
                                                    stdx::option<expr_handle>{value},
                                                    decl_modifiers::COMPTIME | access,
                                                    stdx::none,
                                                    stdx::none,
                                                    gates));
    }
}

auto parse_destructure(ast::parser&           parser,
                       const syntax::token_t& start_token,
                       source_location        span_start,
                       decl_modifiers modifiers) -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    constexpr auto disallowed{decl_modifiers::EXTERN | decl_modifiers::EXPORT};
    if ((modifiers & disallowed) != decl_modifiers{}) {
        return make_syntax_err("A destructuring declaration can't be 'extern' or 'export'",
                               syntax::error::ILLEGAL_DECL_MODIFIERS,
                               start_token);
    }

    parser.advance();
    const auto pattern_tok{parser.get_current_token()};
    const auto pattern_raw{[&] -> stdx::result<expr_handle, syntax::diagnostic> {
        const ast::parser::pattern_scope pattern_scope{parser, true};
        // Stopping short of the lowest precedence keeps the `=` for the value
        const auto parsed{TRY(parser.parse_expression(syntax::bind_precedence::ASSIGNMENT))};
        return parser.peek_token_is(syntax::token_type_t::BW_OR)
                   ? bound_pattern_expr::parse(parser, parsed)
                   : stdx::result<expr_handle, syntax::diagnostic>{parsed};
    }()};
    if (!pattern_raw) { return stdx::err{pattern_raw.error()}; }
    if (!match_pattern_handle::any_compatible((*pattern_raw)->get_kind())) {
        return make_syntax_err("Expected a pattern to destructure into",
                               syntax::error::ILLEGAL_MATCH_PATTERN,
                               pattern_tok);
    }
    const match_pattern_handle pattern{*pattern_raw};

    const auto [decl_type, initialized]{TRY(explicit_type::parse_opt_init(parser))};
    if (!initialized) {
        return make_syntax_err("A destructuring declaration needs a value to take apart",
                               syntax::error::DECL_MISSING_VALUE,
                               start_token);
    }

    const bool is_comptime_decl{(modifiers & decl_modifiers::COMPTIME) != decl_modifiers{}};
    const bool is_const{is_comptime_decl && (modifiers & decl_modifiers::MUT) == decl_modifiers{}};
    const auto value{[&] -> stdx::result<expr_handle, syntax::diagnostic> {
        const ast::parser::compile_time_scope cx_scope{parser, is_comptime_decl, is_const};
        return parser.parse_expression();
    }()};
    if (!value) { return stdx::err{value.error()}; }

    stdx::option<stmt_handle> otherwise;
    stdx::option<capture_t>   else_capture;
    if (parser.peek_token_is(syntax::token_type_t::ELSE)) {
        if (!parser.in_function_body() && parser.synthesizes_default_wrappers()) {
            return make_syntax_err("A module-level destructuring can't have an `else`; its "
                                   "pattern has to match its value",
                                   syntax::error::ILLEGAL_MATCH_PATTERN,
                                   parser.get_peek_token());
        }
        parser.advance(); // current == else
        else_capture = TRY(try_parse_capture(parser));
        parser.advance();
        otherwise.emplace(TRY(parser.parse_restricted_statement(
            syntax::error::ILLEGAL_IF_BRANCH, syntax::semicolon_behavior::ALLOWED)));
    }

    // A block ends the declaration the way it ends an `if`, so the `;` after it is optional
    const bool ends_in_block{otherwise &&
                             ast::node_id{*otherwise}.get_kind() == node_kind::BLOCK_STATEMENT};
    if (!ends_in_block) {
        TRY(parser.expect_semicolon());
    } else if (parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
        parser.advance();
    }

    auto&                   ast{parser.get_ast()};
    const auto              hidden_name{parser.next_hidden_name()};
    const identifier_handle hidden_ident{parser.add_written_identifier(span_start, hidden_name)};

    const auto names{bound_names_of(ast, *pattern)};
    if (is_const && std::ranges::any_of(names, [](const auto& n) { return n.capture.is_mut; })) {
        return make_syntax_err("A `const` destructuring binds constants, so its captures can't "
                               "be `mut`",
                               syntax::error::ILLEGAL_CAPTURE,
                               pattern_tok);
    }

    // A pass that only looks at the source keeps it as written
    if (!parser.synthesizes_default_wrappers()) {
        const auto source{parser.add_node<stmt_handle, decl_stmt>(span_start,
                                                                  start_token,
                                                                  hidden_ident,
                                                                  decl_type,
                                                                  stdx::option<expr_handle>{*value},
                                                                  modifiers,
                                                                  stdx::none,
                                                                  stdx::none,
                                                                  stdx::none)};
        auto&      written{ast.get_as_mut<decl_stmt>(*source)};
        written.destructure.emplace(pattern, otherwise, else_capture);
        return source;
    }

    const auto aliases{[&](auto&& pred) {
        return std::ranges::any_of(names,
                                   [&](const bound_name& n) { return pred(n.capture.modifier); });
    }};
    const auto wants_view{aliases([](const type_modifier& m) { return m.is_ref() || m.is_ptr(); })};
    const auto at_module_scope{!parser.in_function_body()};
    if (wants_view && (is_comptime_decl || at_module_scope)) {
        return make_syntax_err(
            is_comptime_decl ? "A compile-time destructuring binds values, so its captures can't "
                               "take a reference or pointer"
                             : "A module-level destructuring binds values, so its captures can't "
                               "take a reference or pointer",
            syntax::error::ILLEGAL_CAPTURE,
            pattern_tok);
    }

    // A plain place is already safe to name again, and may hold a reference of its own
    const auto reuses_place{wants_view && is_plain_field_chain(ast, **value)};
    if (reuses_place && decl_type) {
        return make_syntax_err("A destructuring that aliases a place takes the place's own type",
                               syntax::error::ILLEGAL_CAPTURE,
                               pattern_tok);
    }

    // The value runs once. A place keeps its identity for captures that alias it
    const auto wants_mutable{
        aliases([](const type_modifier& m) { return m.is_mutable_ref() || m.is_mutable_ptr(); })};
    const auto wants_poly{aliases([](const type_modifier& m) { return m.is_poly(); })};
    const auto keeps_place{wants_view && is_place_shaped(*value)};
    if (keeps_place && decl_type) {
        return make_syntax_err("A destructuring that aliases a place takes the place's own type",
                               syntax::error::ILLEGAL_CAPTURE,
                               pattern_tok);
    }
    auto view_tag{parser.get_current_token()};
    view_tag.type = wants_poly      ? syntax::token_type_t::AND_MUT_POLY
                    : wants_mutable ? syntax::token_type_t::AND_MUT
                                    : syntax::token_type_t::BW_AND;
    const auto initializer{keeps_place ? make_view_of(parser, type_modifier{view_tag}, *value)
                                       : *value};

    const auto hidden_modifiers{(at_module_scope || is_comptime_decl) ? decl_modifiers::COMPTIME
                                                                      : decl_modifiers::LET};
    stdx::option<stmt_handle> first;
    const auto                add_statement{[&](stmt_handle stmt) {
        if (first) {
            parser.queue_synthesized(stmt);
        } else {
            first.emplace(stmt);
        }
    }};
    if (!reuses_place) {
        const auto hidden{
            parser.add_node<stmt_handle, decl_stmt>(span_start,
                                                    start_token,
                                                    hidden_ident,
                                                    decl_type,
                                                    stdx::option<expr_handle>{initializer},
                                                    hidden_modifiers,
                                                    stdx::none,
                                                    stdx::none,
                                                    stdx::none)};
        ast.get_as_mut<decl_stmt>(*hidden).is_synthesized = true;
        add_statement(hidden);
    }
    const ast::node_id root{reuses_place ? **value : *hidden_ident};

    // Proves the pattern can't fail, or runs the `else` when it does
    const auto empty_body{
        parser.add_stmt<block_stmt>(pattern_tok, block_stmt::statements_t{}, false)};
    const auto check{make_binding_match(parser,
                                        root,
                                        pattern,
                                        empty_body,
                                        otherwise,
                                        else_capture,
                                        at_module_scope || is_comptime_decl,
                                        false)};
    if (at_module_scope) {
        add_statement(parser.add_stmt<discard_stmt>(pattern_tok, check));
    } else {
        add_statement(parser.add_stmt<expr_stmt>(pattern_tok, check, true));
    }

    const auto carried{modifiers & ACCESS_MODIFIERS};
    for (const auto& name : names) {
        const auto              loc{parser.get_location_of(*name.capture.payload)};
        const auto&             ident{ast.get_as<identifier_expr>(*name.capture.payload)};
        const identifier_handle bound{parser.add_written_identifier(loc, ident.name, ident.name)};
        auto                    access{make_path_access(parser, root, name)};
        const auto is_view{name.capture.modifier.is_ref() || name.capture.modifier.is_ptr()};
        if (is_view) { access = make_view_of(parser, name.capture.modifier, access); }

        const auto copied{name.capture.is_mut ? decl_modifiers::MUT : decl_modifiers{}};
        const auto binding{is_view
                               ? decl_modifiers::LET
                               : copied | (modifiers & (decl_modifiers::LET | decl_modifiers::MUT |
                                                        decl_modifiers::COMPTIME))};
        const auto decl{parser.add_node<stmt_handle, decl_stmt>(loc,
                                                                start_token,
                                                                bound,
                                                                stdx::option<explicit_type_id>{},
                                                                stdx::option<expr_handle>{access},
                                                                binding | carried,
                                                                stdx::none,
                                                                stdx::none,
                                                                stdx::none)};
        add_statement(decl);
    }
    return *first;
}

namespace {

// A capture's view of the value its pattern takes apart: as much access as its names ask for
[[nodiscard]] auto parse_capture_pattern(ast::parser& parser)
    -> stdx::result<capture_t, syntax::diagnostic> {
    const auto pattern_tok{parser.get_current_token()};
    const auto pattern_raw{[&] -> stdx::result<expr_handle, syntax::diagnostic> {
        const ast::parser::pattern_scope pattern_scope{parser, true};
        // Stopping short of the lowest precedence leaves the closing `|` alone
        return parser.parse_expression(syntax::bind_precedence::ASSIGNMENT);
    }()};
    if (!pattern_raw) { return stdx::err{pattern_raw.error()}; }
    if (!match_pattern_handle::any_compatible((*pattern_raw)->get_kind())) {
        return make_syntax_err("Expected a pattern to destructure into",
                               syntax::error::ILLEGAL_MATCH_PATTERN,
                               pattern_tok);
    }
    const match_pattern_handle pattern{*pattern_raw};

    auto       view_tok{parser.get_current_token()};
    const auto names{bound_names_of(parser.get_ast(), *pattern)};
    const auto any_name{[&](auto&& pred) {
        return std::ranges::any_of(names,
                                   [&](const bound_name& n) { return pred(n.capture.modifier); });
    }};
    const auto wants_view{
        any_name([](const type_modifier& m) { return m.is_ref() || m.is_ptr(); })};
    if (any_name([](const type_modifier& m) { return m.is_poly(); })) {
        view_tok.type = syntax::token_type_t::AND_MUT_POLY;
    } else if (any_name([](const type_modifier& m) {
                   return m.is_mutable_ref() || m.is_mutable_ptr();
               })) {
        view_tok.type = syntax::token_type_t::AND_MUT;
    } else {
        view_tok.type = syntax::token_type_t::BW_AND;
    }

    const identifier_handle hidden{
        parser.add_written_identifier(parser.get_location_of(*pattern), parser.next_hidden_name())};
    return capture_t{
        .modifier = wants_view ? type_modifier{view_tok} : type_modifier{},
        .payload  = discardable_ident_handle{*hidden},
        .pattern  = pattern,
    };
}

} // namespace

auto wrap_captured_body(ast::parser&                   parser,
                        const stdx::option<capture_t>& capture,
                        stmt_handle                    body,
                        bool                           is_comptime,
                        bool                           is_statement) -> stmt_handle {
    if (!capture || !capture->pattern || !parser.synthesizes_default_wrappers()) { return body; }
    const auto tok{parser.get_current_token()};
    const auto matched{make_binding_match(parser,
                                          *capture->payload,
                                          *capture->pattern,
                                          body,
                                          stdx::none,
                                          stdx::none,
                                          is_comptime,
                                          true)};
    return parser.add_stmt<expr_stmt>(tok, matched, is_statement);
}

namespace {

[[nodiscard]] auto wrap_captured_block(ast::parser&                   parser,
                                       const stdx::option<capture_t>& capture,
                                       block_handle                   block,
                                       bool                           is_comptime) -> block_handle {
    if (!capture || !capture->pattern || !parser.synthesizes_default_wrappers()) { return block; }
    const auto tok{parser.get_current_token()};
    const auto wrapped{wrap_captured_body(parser, capture, stmt_handle{*block}, is_comptime, true)};
    block_stmt::statements_t statements;
    statements.emplace_back(wrapped);
    return block_handle{parser.add_stmt<block_stmt>(tok, std::move(statements), false)};
}

// The `mut` of `|mut v|`, a copy the body may write to, which a view of the value can't also be
auto parse_capture_mut(ast::parser& parser) -> stdx::result<bool, syntax::diagnostic> {
    if (!parser.current_token_is(syntax::token_type_t::MUT)) { return false; }
    parser.advance();
    if (!type_modifier{parser.get_current_token()}.is_value()) {
        return make_syntax_err("A `mut` capture is a copy; to write through to the value itself, "
                               "capture it as `|&mut v|`",
                               syntax::error::ILLEGAL_CAPTURE,
                               parser.get_current_token());
    }
    return true;
}

// `|v|`, `|&mut v|`, or `|_|`, with the current token on the opening `|`
auto parse_capture_body(ast::parser& parser) -> stdx::result<capture_t, syntax::diagnostic> {
    if (starts_destructure_pattern(parser)) {
        parser.advance();
        auto capture{TRY(parse_capture_pattern(parser))};
        TRY(parser.expect_peek(syntax::token_type_t::BW_OR));
        return capture;
    }

    type_modifier modifier;
    if (parser.peek_token_is(syntax::token_type_t::UNDERSCORE)) {
        parser.advance();
        const auto discarded{
            parser.add_node<discardable_ident_handle, ast::discarded>(parser.get_current_token())};
        TRY(parser.expect_peek(syntax::token_type_t::BW_OR));
        return capture_t{.modifier = modifier, .payload = discarded};
    }

    parser.advance();
    const bool is_mut{TRY(parse_capture_mut(parser))};
    modifier = type_modifier{parser.get_current_token()};
    if (!modifier.is_value()) { parser.advance(); }
    if ((is_mut || !modifier.is_value()) &&
        parser.current_token_is(syntax::token_type_t::UNDERSCORE)) {
        return make_syntax_err("A discarded capture `_` can't take a modifier",
                               syntax::error::ILLEGAL_CAPTURE,
                               parser.get_current_token());
    }
    const discardable_ident_handle payload{TRY(identifier_expr::parse(parser))};
    TRY(parser.expect_peek(syntax::token_type_t::BW_OR));
    return capture_t{.modifier = modifier, .payload = payload, .is_mut = is_mut};
}

} // namespace

auto try_parse_capture(ast::parser& parser)
    -> stdx::result<stdx::option<capture_t>, syntax::diagnostic> {
    if (!parser.peek_token_is(syntax::token_type_t::BW_OR)) { return stdx::none; }
    parser.advance(); // current == |
    return stdx::option<capture_t>{TRY(parse_capture_body(parser))};
}

namespace {

struct capturing_alternate {
    stdx::option<stmt_handle> body;
    stdx::option<capture_t>   capture;
};

// `else B` / `else |e| B`; an `else` capture needs a payload capture to pair with
auto try_parse_capturing_alternate(ast::parser&  parser,
                                   bool          has_payload_capture,
                                   syntax::error error)
    -> stdx::result<capturing_alternate, syntax::diagnostic> {
    if (!parser.peek_token_is(syntax::token_type_t::ELSE)) { return capturing_alternate{}; }
    parser.advance(); // current == else
    const auto else_token{parser.get_current_token()};
    const auto else_capture{TRY(try_parse_capture(parser))};
    if (else_capture && !has_payload_capture) {
        return make_syntax_err("An `else` capture needs a payload capture after the condition",
                               syntax::error::ILLEGAL_CAPTURE,
                               else_token);
    }
    parser.advance(); // current == the alternate's first token
    const auto body{
        TRY(parser.parse_restricted_statement(error, syntax::semicolon_behavior::ALLOWED))};
    return capturing_alternate{.body = body, .capture = else_capture};
}

} // namespace

auto if_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    // `if !comptime a else b` is `if comptime b else a`
    const bool negated{parser.peek_token_is(syntax::token_type_t::BANG)};
    if (negated) {
        auto missing{parser.peek_error(syntax::token_type_t::LPAREN)};
        parser.advance();
        if (!parser.peek_token_is(syntax::token_type_t::COMPTIME)) {
            return stdx::err{std::move(missing)};
        }
    }

    bool comptime_condition{false};
    if (parser.peek_token_is(syntax::token_type_t::COMPTIME)) {
        comptime_condition = true;
        parser.advance();
    }
    if (negated && parser.peek_token_is(syntax::token_type_t::LPAREN)) {
        return make_syntax_err("`if !comptime` takes no condition; to negate one, write "
                               "`if comptime (!x)`",
                               syntax::error::UNEXPECTED_TOKEN,
                               parser.get_peek_token());
    }

    const auto errors_before{parser.recovered_errors()};

    // `if comptime a else b` has no condition: it branches on the evaluation context itself
    stdx::option<expr_handle> condition;
    if (!comptime_condition || parser.peek_token_is(syntax::token_type_t::LPAREN)) {
        // Conditions have to be surrounded by parentheses
        TRY(parser.expect_peek(syntax::token_type_t::LPAREN));
        parser.advance();
        if (parser.current_token_is(syntax::token_type_t::RPAREN)) {
            return make_syntax_err("If expressions must have a condition",
                                   syntax::error::IF_MISSING_CONDITION,
                                   start_token);
        }

        const ast::parser::compile_time_scope cx_scope{parser, comptime_condition};
        condition.emplace(TRY(parser.parse_expression()));
        if (parser.cuts_header(syntax::token_type_t::RPAREN)) {
            return parser.header_alone(
                parser.peek_error(syntax::token_type_t::RPAREN), *condition, errors_before);
        }
        TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    }
    const auto payload_capture{condition ? TRY(try_parse_capture(parser)) : stdx::none};

    // With its branch still to be written, the next line's statement isn't one
    if (condition && parser.ends_before_body(start_token, errors_before)) {
        return parser.header_alone(
            parser.peek_error(syntax::token_type_t::LBRACE), *condition, errors_before);
    }

    // The consequence and alternate are trivially handled by restricted statement parsers
    const auto header_end{parser.mark_statement()};
    parser.advance();
    auto branch{parser.parse_restricted_statement(syntax::error::ILLEGAL_IF_BRANCH,
                                                  syntax::semicolon_behavior::ALLOWED)};
    if (!branch) {
        if (header_end && condition && parser.rewind_to_header(*header_end, branch.error())) {
            return parser.header_alone(std::move(branch.error()), *condition, errors_before);
        }
        return stdx::err{std::move(branch.error())};
    }
    const auto consequence{
        wrap_captured_body(parser, payload_capture, *branch, comptime_condition, false)};
    auto alternate{TRY(try_parse_capturing_alternate(
        parser, payload_capture.has_value(), syntax::error::ILLEGAL_IF_BRANCH))};
    if (alternate.body) {
        alternate.body = wrap_captured_body(
            parser, alternate.capture, *alternate.body, comptime_condition, false);
    }

    return parser.add_expr<if_expr>(start_token,
                                    comptime_condition,
                                    condition,
                                    consequence,
                                    alternate.body,
                                    payload_capture,
                                    alternate.capture,
                                    negated);
}

auto index_expr::parse(ast::parser& parser, expr_handle array)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    if (parser.peek_token_is(syntax::token_type_t::RBRACKET)) {
        return make_syntax_err("Cannot index into an array without an index expression",
                               syntax::error::INDEX_MISSING_EXPRESSION,
                               start_token);
    }
    parser.advance();

    const ast::parser::pattern_scope plain_scope{parser, false};
    const auto                       idx_expr{TRY(parser.parse_expression())};
    TRY(parser.expect_peek(syntax::token_type_t::RBRACKET));
    return parser.add_expr<index_expr>(start_token, array, idx_expr);
}

auto infinite_loop_expr::parse(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    return parse(parser, false);
}

auto infinite_loop_expr::parse(ast::parser& parser, bool is_unrolled)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));

    const block_handle block{TRY(block_stmt::parse(parser))};
    return parser.add_expr<infinite_loop_expr>(start_token, block, is_unrolled);
}

auto cfg_value_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    using syntax::token_type_t;
    const auto start_token{parser.get_current_token()};

    TRY(parser.expect_peek(token_type_t::LPAREN));
    parser.advance();
    if (parser.current_token_is(token_type_t::RPAREN)) {
        return make_syntax_err("@cfgValue requires an argument",
                               syntax::error::CFG_VALUE_MISSING_ARGUMENT,
                               start_token);
    }

    std::vector<guard>        guards;
    stdx::option<expr_handle> fallback;
    bool                      force_break{false};

    // Parses the rest of a `<pred>, <pred>, ... => <val>` arm after its first predicate
    const auto parse_guard_rest = [&](expr_handle first) -> stdx::result<void, syntax::diagnostic> {
        std::vector<expr_handle> predicates{first};
        bool                     arm_force_break{false};
        while (parser.peek_token_is(token_type_t::COMMA)) {
            parser.advance(); // current = ,
            if (parser.peek_token_is(token_type_t::FAT_ARROW)) {
                arm_force_break = true; // trailing comma: keep one predicate per line
                break;
            }
            parser.advance(); // predicate's first token
            predicates.emplace_back(TRY(parser.parse_expression()));
        }
        TRY(parser.expect_peek(token_type_t::FAT_ARROW));
        parser.advance();
        const auto value{TRY(parser.parse_expression())};
        guards.emplace_back(guard{std::move(predicates), value, arm_force_break});
        return {};
    };

    // Parses one guard arm or the `_ => <val>` fallback
    const auto parse_guard_arm = [&] -> stdx::result<void, syntax::diagnostic> {
        if (parser.current_token_is(token_type_t::UNDERSCORE)) {
            if (fallback) {
                return make_syntax_err("@cfgValue guard form allows only one '_ =>' arm",
                                       syntax::error::CFG_VALUE_DUPLICATE_FALLBACK,
                                       parser.get_current_token());
            }
            TRY(parser.expect_peek(token_type_t::FAT_ARROW));
            parser.advance();
            fallback.emplace(TRY(parser.parse_expression()));
            return {};
        }
        const auto first{TRY(parser.parse_expression())};
        return parse_guard_rest(first);
    };

    if (!parser.current_token_is(token_type_t::UNDERSCORE)) {
        const auto first{TRY(parser.parse_expression())};
        if (parser.peek_token_is(token_type_t::RPAREN)) {
            parser.advance();
            return parser.add_expr<cfg_value_expr>(start_token,
                                                   stdx::option<expr_handle>{first},
                                                   std::vector<guard>{},
                                                   stdx::option<expr_handle>{});
        }
        TRY(parse_guard_rest(first));
    } else {
        TRY(parse_guard_arm());
    }

    while (parser.peek_token_is(token_type_t::COMMA)) {
        parser.advance(); // ,
        if (parser.peek_token_is(token_type_t::RPAREN)) {
            force_break = true; // trailing comma: keep one arm per line
            break;
        }
        parser.advance(); // arm's first token
        TRY(parse_guard_arm());
    }

    TRY(parser.expect_peek(token_type_t::RPAREN));
    if (guards.empty() && !fallback) {
        return make_syntax_err("@cfgValue guard form requires at least one arm",
                               syntax::error::CFG_VALUE_EMPTY_GUARD,
                               start_token);
    }
    return parser.add_expr<cfg_value_expr>(
        start_token, stdx::option<expr_handle>{}, std::move(guards), fallback, force_break);
}

namespace {

// The binding a store or address-of lands in: `x` in `x.a[i] = v` or `^mut x.a`
auto note_written_root(ast::parser& parser, expr_handle target) -> void {
    const auto& tree{parser.get_ast()};
    while (true) {
        if (const auto dot{tree.get_as_opt<dot_expr>(target)}) {
            target = dot->object;
        } else if (const auto index{tree.get_as_opt<index_expr>(target)}) {
            target = index->array;
        } else {
            break;
        }
    }
    if (const auto ident{tree.get_as_opt<identifier_expr>(target)}) {
        parser.note_binding_write(ident->name);
    }
}

template <NodeData Expr>
[[nodiscard]] auto parse_infix(ast::parser& parser, expr_handle lhs)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    const auto op_token{parser.get_current_token()};
    if (parser.peek_token_is(syntax::token_type_t::END)) {
        return make_syntax_err("Infix expressions require a right-hand operand",
                               syntax::error::INFIX_MISSING_RHS,
                               op_token);
    }

    auto [current_precedence, current_binding]{parser.get_current_precedence()};
    if (current_binding && current_binding->right_assoc) {
        current_precedence =
            static_cast<syntax::bind_precedence>(std::to_underlying(current_precedence) - 1);
    }

    const auto lhs_start{parser.get_location_of(*lhs)};
    parser.advance();
    const auto rhs{TRY(parser.parse_expression(current_precedence))};
    if constexpr (std::same_as<Expr, assignment_expr>) { note_written_root(parser, lhs); }
    return parser.add_expr<Expr>(lhs_start, op_token, lhs, rhs);
}

} // namespace

#define MAKE_INFIX_PARSER(Type)                            \
    auto Type::parse(ast::parser& parser, expr_handle lhs) \
        -> stdx::result<expr_handle, syntax::diagnostic> { \
        PROFILE_FINE_FUNCTION();                           \
        return parse_infix<Type>(parser, lhs);             \
    }

MAKE_INFIX_PARSER(assignment_expr)
MAKE_INFIX_PARSER(binary_expr)

namespace {

// A keyword right after `.` can only be a name, so `.weak` and `x.type` read as members
[[nodiscard]] auto is_keyword_member(const syntax::token_t& token) noexcept -> bool {
    return token.type != syntax::token_type_t::IDENT && token.slice != "_" &&
           syntax::token_type::is_valid_identifier_name(token.slice);
}

// The name after a `.`, with the parser on it
[[nodiscard]] auto parse_member_name(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    auto token{parser.get_current_token()};
    if (!is_keyword_member(token)) { return identifier_expr::parse(parser); }
    const auto name{parser.get_ast().intern(token.slice)};
    token.type = syntax::token_type_t::IDENT;
    return parser.add_expr<identifier_expr>(token, name);
}

// A tuple element's index after a `.`, with the parser on it; its name keeps the integer token
[[nodiscard]] auto parse_element_index(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    const auto token{parser.get_current_token()};
    if (token.slice.size() > 1 && token.slice.starts_with('0')) {
        return make_syntax_err(
            fmt::format("A tuple element index cannot have a leading zero, found '{}'",
                        token.slice),
            syntax::error::ILLEGAL_IDENTIFIER,
            token);
    }
    return parser.add_expr<identifier_expr>(token, parser.get_ast().intern(token.slice));
}

} // namespace

auto dot_expr::parse(ast::parser& parser, expr_handle outer)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    // A `.` ending its line before a keyword is a member still to be written
    const auto& next{parser.get_peek_token()};
    if (parser.recovers() && next.line > start_token.line &&
        next.type != syntax::token_type_t::IDENT) {
        return stdx::err{parser.peek_error(syntax::token_type_t::IDENT)};
    }
    if (parser.peek_token_is(syntax::token_type_t::INT_10)) {
        parser.advance();
        const identifier_handle index{TRY(parse_element_index(parser))};
        return parser.add_expr<dot_expr>(start_token, outer, index);
    }
    if (is_keyword_member(parser.get_peek_token())) {
        parser.advance();
    } else {
        TRY(parser.expect_peek(syntax::token_type_t::IDENT));
    }
    const identifier_handle inner{TRY(parse_member_name(parser))};
    return parser.add_expr<dot_expr>(start_token, outer, inner);
}

namespace {

[[nodiscard]] auto parse_range_upper(ast::parser& parser, syntax::bind_precedence prec)
    -> stdx::result<stdx::option<expr_handle>, syntax::diagnostic> {
    // A pattern's `if` opens its guard: `1.. if c => ...`
    if (!ast::parser::get_prefix_fn_opt(parser.get_peek_token().type) ||
        (parser.in_pattern() && parser.peek_token_is(syntax::token_type_t::IF))) {
        return stdx::option<expr_handle>{};
    }
    parser.advance();
    return stdx::option<expr_handle>{TRY(parser.parse_expression(prec))};
}

} // namespace

auto range_expr::parse(ast::parser& parser, expr_handle lhs)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto op_token{parser.get_current_token()};
    const auto lhs_start{parser.get_location_of(*lhs)};
    const auto prec{parser.get_current_precedence().first};
    const auto rhs{TRY(parse_range_upper(parser, prec))};
    return parser.add_expr<range_expr>(lhs_start, op_token, stdx::option<expr_handle>{lhs}, rhs);
}

auto range_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto op_token{parser.get_current_token()};
    const auto prec{parser.get_current_precedence().first};
    const auto rhs{TRY(parse_range_upper(parser, prec))};
    return parser.add_expr<range_expr>(op_token, stdx::option<expr_handle>{}, rhs);
}

auto parse_member_or_await(ast::parser& parser, expr_handle outer)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    // A field named `await` is written `x.@"await"`
    if (parser.peek_token_is(syntax::token_type_t::AWAIT)) {
        parser.advance();
        return await_expr::parse(parser, outer);
    }
    return dot_expr::parse(parser, outer);
}

auto await_expr::parse(ast::parser& parser, expr_handle lhs)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto await_token{parser.get_current_token()};
    const auto lhs_start{parser.get_location_of(*lhs)};
    return parser.add_expr<await_expr>(lhs_start, await_token, lhs);
}

auto unwrap_expr::parse(ast::parser& parser, expr_handle lhs)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto op_token{parser.get_current_token()};
    const auto lhs_start{parser.get_location_of(*lhs)};
    return parser.add_expr<unwrap_expr>(lhs_start, op_token, lhs);
}

auto with_expr::parse(ast::parser& parser, expr_handle base)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto op_token{parser.get_current_token()};
    const auto base_start{parser.get_location_of(*base)};
    TRY(parser.expect_peek(syntax::token_type_t::DOT));
    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));
    const auto overrides{TRY(initializer_expr::parse(parser, stdx::none))};
    return parser.add_expr<with_expr>(base_start, op_token, base, overrides);
}

auto step_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto op_token{parser.get_current_token()};
    parser.advance();
    const auto operand{TRY(parser.parse_expression(syntax::bind_precedence::PREFIX))};
    return parser.add_expr<step_expr>(op_token, operand, true);
}

auto step_expr::parse_postfix(ast::parser& parser, expr_handle lhs)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto op_token{parser.get_current_token()};
    const auto lhs_start{parser.get_location_of(*lhs)};
    return parser.add_expr<step_expr>(lhs_start, op_token, lhs, false);
}

auto step_expr::parse_plus_plus(ast::parser& parser, expr_handle lhs)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    if (ast::parser::get_prefix_fn_opt(parser.get_peek_token().type)) {
        return binary_expr::parse(parser, lhs);
    }
    return parse_postfix(parser, lhs);
}

auto initializer_expr::parse(ast::parser& parser, stdx::option<expr_handle> object)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    std::vector<initializer> initializers;
    bool                     force_break{false};
    while (!parser.peek_token_is(syntax::token_type_t::RBRACE) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        stdx::option<implicit_access_handle> member;

        // `.|name|` in a pattern binds the field `name` to a capture of the same name
        const bool shorthand{parser.in_pattern() &&
                             parser.peek_token_is(syntax::token_type_t::DOT) && [&] {
                                 const ast::parser::transaction tx{parser};
                                 parser.advance();
                                 return parser.peek_token_is(syntax::token_type_t::BW_OR);
                             }()};
        if (shorthand) {
            parser.advance();
            const auto dot{parser.get_current_token()};
            // The name follows the `|`, after the capture's modifier if it has one
            const auto name_token{[&] {
                const ast::parser::transaction tx{parser};
                parser.advance();
                parser.advance();
                if (parser.current_token_is(syntax::token_type_t::MUT)) { parser.advance(); }
                if (!type_modifier{parser.get_current_token()}.is_value()) { parser.advance(); }
                return parser.get_current_token();
            }()};
            if (name_token.type == syntax::token_type_t::UNDERSCORE) {
                return make_syntax_err("`.|_|` names no field; write `.name = _` to skip one",
                                       syntax::error::ILLEGAL_CAPTURE,
                                       name_token);
            }

            parser.advance();
            const auto value{TRY(capture_pattern_expr::parse(parser))};
            const auto spelled{
                name_token.is_raw_identifier()
                    ? parser.get_ast().intern(name_token.materialize_raw_identifier())
                    : parser.get_ast().intern(name_token.slice)};
            const identifier_handle field{parser.add_expr<identifier_expr>(name_token, spelled)};
            member.emplace(parser.add_expr<implicit_access_expr>(dot, field));
            initializers.emplace_back(member, value, true);

            if (!parser.peek_token_is(syntax::token_type_t::RBRACE)) {
                TRY(parser.expect_peek(syntax::token_type_t::COMMA));
                force_break = parser.peek_token_is(syntax::token_type_t::RBRACE);
            }
            continue;
        }

        // `.field = value` names a field, while `.red` or `.{...}` alone is a positional value
        const bool named{parser.peek_token_is(syntax::token_type_t::DOT) && [&] {
            const ast::parser::transaction tx{parser};
            parser.advance();
            parser.advance();
            return parser.peek_token_is(syntax::token_type_t::ASSIGN);
        }()};
        if (named) {
            parser.advance();
            member.emplace(TRY(implicit_access_expr::parse(parser)));
            TRY(parser.expect_peek(syntax::token_type_t::ASSIGN));
        }

        // Positional entry: `value` (array-style `T{ a, b, c }`)
        parser.advance();
        const auto value{TRY(parser.parse_expression())};
        initializers.emplace_back(member, value, false);

        // `.{ pre, rest..., post }` lists each value of the pack or tuple just parsed
        if (parser.peek_token_is(syntax::token_type_t::ELLIPSIS)) {
            if (named || parser.in_pattern()) {
                return make_syntax_err(
                    named ? "A named field takes one value, not a spread pack"
                          : "A pattern lists a pattern for each value, so it can't spread a pack",
                    syntax::error::PACK_EXPANSION_MISPLACED,
                    parser.get_peek_token());
            }
            parser.advance();
            initializers.back().spread = true;
        }

        if (!parser.peek_token_is(syntax::token_type_t::RBRACE)) {
            TRY(parser.expect_peek(syntax::token_type_t::COMMA));
            // A comma right before `}` is a trailing comma: keep one entry per line.
            force_break = parser.peek_token_is(syntax::token_type_t::RBRACE);
        }
    }
    TRY(parser.expect_peek(syntax::token_type_t::RBRACE));

    return parser.add_expr<initializer_expr>(
        start_token, object, std::move(initializers), force_break);
}

auto label_expr::parse(ast::parser& parser, expr_handle name)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    if (!name.is<identifier_expr>()) {
        return make_syntax_err(
            "Labels may only be identifiers", syntax::error::ILLEGAL_LABEL, start_token);
    }
    parser.advance();

    // A loop's `else` value ends the body without a semicolon
    using syntax::token_type_t;
    const bool loop_body{parser.current_token_is(token_type_t::FOR) ||
                         parser.current_token_is(token_type_t::WHILE) ||
                         parser.current_token_is(token_type_t::LOOP) ||
                         parser.current_token_is(token_type_t::DO) ||
                         parser.current_token_is(token_type_t::UNROLL)};
    const auto raw_stmt{TRY(parser.parse_statement(
        loop_body ? syntax::semicolon_behavior::ALLOWED : syntax::semicolon_behavior::REQUIRE))};
    // A loop with its body still to be written has nothing to label, only what did read
    const auto unread{parser.get_ast().get_as_opt<expr_stmt>(raw_stmt)};
    if (unread && unread->expression.is<error_expr>()) { return unread->expression; }
    const auto body{TRY(deconstruct_body(parser, raw_stmt))};

    return parser.add_expr<label_expr>(
        start_token, stdx::option<identifier_handle>{identifier_handle{name}}, body);
}

auto label_expr::is_comptime(const AST& ast) const noexcept -> bool {
    if (const auto block{ast.get_as_opt<block_stmt>(body)}) { return block->is_comptime; }
    return false;
}

auto parse_comptime_expr(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    if (parser.peek_token_is(syntax::token_type_t::LBRACE)) {
        parser.advance();
        const auto raw_stmt{TRY(block_stmt::parse(parser, true))};
        return parser.add_expr<label_expr>(
            start_token, stdx::option<identifier_handle>{}, raw_stmt);
    }

    // `comptime name: { ... }` is a labeled block; any other `comptime name` starts an expression
    const bool labeled{[&] {
        if (!parser.peek_token_is(syntax::token_type_t::IDENT)) { return false; }
        const ast::parser::transaction tx{parser};
        parser.advance();
        return parser.peek_token_is(syntax::token_type_t::COLON);
    }()};
    if (labeled) {
        parser.advance();
        const identifier_handle ident{TRY(identifier_expr::parse(parser))};
        TRY(parser.expect_peek(syntax::token_type_t::COLON));
        parser.advance();
        const ast::parser::compile_time_scope cx_scope{parser, true};
        const auto                            raw_stmt{TRY(parser.parse_statement())};
        const auto body{TRY(label_expr::deconstruct_body(parser, raw_stmt))};
        if (!body.is<block_stmt>()) {
            return make_syntax_err("Comptime labels may only be applied to blocks",
                                   syntax::error::ILLEGAL_LABEL_STATEMENT,
                                   parser.get_span_of(*raw_stmt));
        }

        parser.get_ast().get_as_mut<block_stmt>(*body).is_comptime = true;
        return parser.add_expr<label_expr>(
            start_token, stdx::option<identifier_handle>{ident}, body);
    }

    return comptime_expr::parse(parser);
}

auto parse_unrolled_loop(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    using syntax::token_type_t;
    const auto unroll_token{parser.get_current_token()};
    const auto loop_type{parser.get_peek_token().type};
    switch (loop_type) {
    case token_type_t::FOR:
    case token_type_t::WHILE:
    case token_type_t::DO:
    case token_type_t::LOOP:  break;
    default:
        return make_syntax_err("Expected a `for`, `while`, `do`, or `loop` after 'unroll'",
                               syntax::error::UNROLL_MISSING_LOOP,
                               unroll_token);
    }
    parser.advance();

    switch (loop_type) {
    case token_type_t::FOR:   return for_loop_expr::parse(parser, true);
    case token_type_t::WHILE: return while_loop_expr::parse(parser, true);
    case token_type_t::DO:    return do_while_loop_expr::parse(parser, true);
    default:                  return infinite_loop_expr::parse(parser, true);
    }
}

auto comptime_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    if (parser.peek_token_is(syntax::token_type_t::END) ||
        parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
        return make_syntax_err("Expected an expression after 'comptime'",
                               syntax::error::PREFIX_MISSING_OPERAND,
                               start_token);
    }
    if (parser.in_compile_time_position()) {
        return make_syntax_err(
            "Redundant 'comptime': this expression is already evaluated at compile time",
            syntax::error::REDUNDANT_COMPTIME,
            start_token);
    }
    parser.advance();

    const ast::parser::compile_time_scope cx_scope{parser, true};
    const auto operand{TRY(parser.parse_expression(syntax::bind_precedence::PREFIX))};
    return parser.add_expr<comptime_expr>(start_token, operand);
}

auto move_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    parser.advance();

    // `move` binds tighter than what follows the name, so `move x?` unwraps the moved value
    auto operand{TRY(identifier_expr::parse(parser))};
    parser.note_identifier_reference(parser.get_ast().get_as<identifier_expr>(operand).name,
                                     operand);
    while (field_follows(parser)) {
        parser.advance();
        operand = TRY(dot_expr::parse(parser, operand));
    }
    if (parser.peek_token_is(syntax::token_type_t::LBRACKET)) {
        return make_syntax_err("`move` takes a local, a parameter or a field of one; take an "
                               "element with `std.mem.replace`, which leaves a value in its place",
                               syntax::error::ILLEGAL_MOVE_OPERAND,
                               start_token);
    }
    return parser.add_expr<move_expr>(start_token, operand);
}

auto label_expr::deconstruct_body(ast::parser& parser, stmt_handle raw_stmt)
    -> stdx::result<labeled_node_handle, syntax::diagnostic> {
    switch (raw_stmt->get_kind()) {
    case node_kind::EXPRESSION_STATEMENT: {
        const auto& stmt{parser.get_node<expr_stmt>(*raw_stmt)};
        switch (stmt.expression->get_kind()) {
        case node_kind::FOR_LOOP_EXPRESSION:
            if (parser.get_node<for_loop_expr>(*stmt.expression).is_unrolled) {
                return make_syntax_err("`unroll for` cannot be labeled; it has no `break`/"
                                       "`continue` to target",
                                       syntax::error::UNROLLED_LOOP_LABELED,
                                       parser.get_span_of(*raw_stmt));
            }
            return stmt.expression;
        case node_kind::WHILE_LOOP_EXPRESSION:
            if (parser.get_node<while_loop_expr>(*stmt.expression).is_unrolled) {
                return make_syntax_err("`unroll while` cannot be labeled; it has no `break`/"
                                       "`continue` to target",
                                       syntax::error::UNROLLED_LOOP_LABELED,
                                       parser.get_span_of(*raw_stmt));
            }
            return stmt.expression;
        case node_kind::DO_WHILE_LOOP_EXPRESSION:
            if (parser.get_node<do_while_loop_expr>(*stmt.expression).is_unrolled) {
                return make_syntax_err("`unroll do ... while` cannot be labeled; it has no `break`/"
                                       "`continue` to target",
                                       syntax::error::UNROLLED_LOOP_LABELED,
                                       parser.get_span_of(*raw_stmt));
            }
            return stmt.expression;
        case node_kind::INFINITE_LOOP_EXPRESSION:
            if (parser.get_node<infinite_loop_expr>(*stmt.expression).is_unrolled) {
                return make_syntax_err("`unroll loop` cannot be labeled; it has no `break`/"
                                       "`continue` to target",
                                       syntax::error::UNROLLED_LOOP_LABELED,
                                       parser.get_span_of(*raw_stmt));
            }
            return stmt.expression;
        case node_kind::IF_EXPRESSION:
        case node_kind::MATCH_EXPRESSION: return stmt.expression;
        default:
            return make_syntax_err("Labeled expressions may only be conditionals or loops",
                                   syntax::error::ILLEGAL_LABEL_EXPRESSION,
                                   parser.get_span_of(*raw_stmt));
        }
    }
    case node_kind::BLOCK_STATEMENT: return raw_stmt;
    default:
        return make_syntax_err("Labeled statements may only be blocks",
                               syntax::error::ILLEGAL_LABEL_STATEMENT,
                               parser.get_span_of(*raw_stmt));
    }
}

auto capture_pattern_expr::parse(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    if (parser.current_token_is(syntax::token_type_t::UNDERSCORE)) {
        const capture_t discard{
            .modifier = {},
            .payload  = parser.add_node<discardable_ident_handle, ast::discarded>(start_token),
        };
        return parser.add_expr<capture_pattern_expr>(start_token, discard, true);
    }
    const auto capture{TRY(parse_capture_body(parser))};
    if (capture.pattern) {
        return make_syntax_err("A capture inside a pattern binds a name; write the pattern itself",
                               syntax::error::ILLEGAL_CAPTURE,
                               start_token);
    }
    return parser.add_expr<capture_pattern_expr>(start_token, capture, false);
}

auto bound_pattern_expr::parse(ast::parser& parser, expr_handle lhs)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto lhs_start{parser.get_location_of(*lhs)};
    parser.advance(); // current == |
    const auto op_token{parser.get_current_token()};
    if (lhs.is<capture_pattern_expr>()) {
        return make_syntax_err("A capture can't bind a second name or follow a discard",
                               syntax::error::ILLEGAL_MATCH_PATTERN,
                               op_token);
    }
    const auto capture{TRY(parse_capture_body(parser))};
    if (capture.pattern) {
        return make_syntax_err("A capture inside a pattern binds a name; write the pattern itself",
                               syntax::error::ILLEGAL_CAPTURE,
                               op_token);
    }
    return parser.add_expr<bound_pattern_expr>(lhs_start, op_token, lhs, capture);
}

namespace {

// One arm pattern, with `|` opening captures
auto parse_arm_pattern(ast::parser& parser)
    -> stdx::result<match_pattern_handle, syntax::diagnostic> {
    const auto                       pattern_tok{parser.get_current_token()};
    const ast::parser::pattern_scope pattern_scope{parser, true};
    const auto                       pattern{TRY(parser.parse_expression())};
    if (!match_pattern_handle::any_compatible(pattern->get_kind())) {
        return make_syntax_err(
            fmt::format("Unmatchable expression '{}' used as a match arm pattern",
                        pattern->display_name()),
            syntax::error::ILLEGAL_MATCH_PATTERN,
            pattern_tok);
    }
    return match_pattern_handle{pattern};
}

// `unroll |x|`, with the current token on `unroll`: a capture that names the value of each arm
auto parse_unrolled_arm_pattern(ast::parser& parser)
    -> stdx::result<match_pattern_handle, syntax::diagnostic> {
    const auto unroll_token{parser.get_current_token()};
    if (!parser.peek_token_is(syntax::token_type_t::BW_OR)) {
        return make_syntax_err("An `unroll` arm names what it binds: `unroll |x| => ...`",
                               syntax::error::ILLEGAL_MATCH_PATTERN,
                               parser.get_peek_token());
    }
    parser.advance(); // current == |
    const auto capture{TRY(parse_capture_body(parser))};
    if (capture.pattern) {
        return make_syntax_err("An `unroll` arm binds a name; take its value apart in the body",
                               syntax::error::ILLEGAL_CAPTURE,
                               unroll_token);
    }
    return match_pattern_handle{
        *parser.add_expr<capture_pattern_expr>(unroll_token, capture, false)};
}

// A capture after `=>` belongs in the pattern: `.v(|x|)` for a payload, `p |x|` for the whole value
[[nodiscard]] auto stale_arm_capture_message(const AST&                               ast,
                                             const std::vector<match_pattern_handle>& patterns,
                                             std::string_view capture) -> std::string {
    const auto first{ast::node_id{patterns.front()}};
    if (first.is<implicit_access_expr>()) {
        const auto& variant{ast.get_as<implicit_access_expr>(first)};
        const auto  name{ast.get_as<identifier_expr>(variant.member).name};
        return fmt::format("A match arm captures in its pattern: write `.{0}({1}) =>` for the "
                           "payload, or `.{0}(_) {1} =>` for the whole value",
                           name,
                           capture);
    }
    if (first.get_kind() == node_kind::DISCARDED) {
        return fmt::format(
            "A match arm captures in its pattern: write `{}` in place of `_` to bind the whole "
            "value",
            capture);
    }
    return fmt::format("A match arm captures in its pattern: write `.v({0}) =>` for a payload, "
                       "or `pattern {0} =>` for the whole value",
                       capture);
}

} // namespace

auto match_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    // `match comptime` selects its live arm at compile time, like `if comptime`.
    bool is_comptime{false};
    if (parser.peek_token_is(syntax::token_type_t::COMPTIME)) {
        is_comptime = true;
        parser.advance();
    }

    // Conditions have to be surrounded by parentheses
    TRY(parser.expect_peek(syntax::token_type_t::LPAREN));
    parser.advance();
    if (parser.current_token_is(syntax::token_type_t::RPAREN)) {
        return make_syntax_err("Match expressions must have a condition",
                               syntax::error::MATCH_EXPR_MISSING_CONDITION,
                               start_token);
    }

    const auto errors_before{parser.recovered_errors()};
    const auto matcher{TRY(parse_compile_time_expression(parser, is_comptime))};
    for (const auto expected : {syntax::token_type_t::RPAREN, syntax::token_type_t::LBRACE}) {
        if (parser.cuts_header(expected)) {
            return parser.header_alone(parser.peek_error(expected), matcher, errors_before);
        }
        TRY(parser.expect_peek(expected));
    }
    if (parser.peek_token_is(syntax::token_type_t::RBRACE)) {
        parser.advance();
        syntax::diagnostic error{"Match expressions must have at least one arm",
                                 syntax::error::ARMLESS_MATCH_EXPR,
                                 start_token};
        if (parser.recovers()) {
            return parser.header_alone(std::move(error), matcher, errors_before);
        }
        return stdx::err{std::move(error)};
    }

    std::vector<arm> arms;
    stdx::opt_size   catch_all_idx;
    usize            arm_idx{0};
    bool             arms_force_break{false};

    // Current token is either the LBRACE at the start or a comma before parsing
    while (!parser.peek_token_is(syntax::token_type_t::RBRACE) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        parser.advance();

        stdx::option<match_pattern_handle> pattern_opt;
        const bool is_unrolled{parser.current_token_is(syntax::token_type_t::UNROLL)};
        if (is_unrolled) {
            if (catch_all_idx) {
                return make_syntax_err("Duplicate catch-all match arm",
                                       syntax::error::ILLEGAL_MATCH_CATCH_ALL,
                                       parser.get_current_token());
            }
            pattern_opt.emplace(TRY(parse_unrolled_arm_pattern(parser)));
            catch_all_idx.emplace(arm_idx);
        } else if (parser.current_token_is(syntax::token_type_t::UNDERSCORE)) {
            if (catch_all_idx) {
                return make_syntax_err("Duplicate catch-all match arm",
                                       syntax::error::ILLEGAL_MATCH_CATCH_ALL,
                                       parser.get_current_token());
            }

            pattern_opt.emplace(parser.add_node<discardable_ident_handle, ast::discarded>(
                parser.get_current_token()));
            catch_all_idx.emplace(arm_idx);
        } else {
            pattern_opt.emplace(TRY(parse_arm_pattern(parser)));
        }

        std::vector<match_pattern_handle> patterns;
        patterns.emplace_back(*pattern_opt);

        // An arm may list several comma-separated patterns before its `=>`.
        const bool is_catch_all_arm{catch_all_idx == arm_idx};
        bool       trailing_comma{false}; // Asks the formatter to break them one per line
        while (parser.peek_token_is(syntax::token_type_t::COMMA)) {
            parser.advance(); // current == COMMA
            if (parser.peek_token_is(syntax::token_type_t::FAT_ARROW)) {
                trailing_comma = true;
                break;
            }
            parser.advance(); // current == the extra pattern's first token
            if (is_unrolled) {
                return make_syntax_err("An `unroll` arm cannot list additional patterns",
                                       syntax::error::ILLEGAL_MATCH_CATCH_ALL,
                                       parser.get_current_token());
            }
            if (is_catch_all_arm || parser.current_token_is(syntax::token_type_t::UNDERSCORE)) {
                return make_syntax_err("A catch-all '_' arm cannot list additional patterns",
                                       syntax::error::ILLEGAL_MATCH_CATCH_ALL,
                                       parser.get_current_token());
            }

            patterns.emplace_back(TRY(parse_arm_pattern(parser)));
        }

        stdx::option<expr_handle> guard;
        if (parser.peek_token_is(syntax::token_type_t::IF)) {
            if (is_unrolled) {
                return make_syntax_err("An `unroll` arm takes every value left, so it can't have a "
                                       "guard",
                                       syntax::error::ILLEGAL_MATCH_CATCH_ALL,
                                       parser.get_peek_token());
            }
            parser.advance(2);
            guard.emplace(TRY(parser.parse_expression()));
            // A guarded `_` can still fall through, so it doesn't catch everything
            if (is_catch_all_arm) { catch_all_idx.reset(); }
        }
        TRY(parser.expect_peek(syntax::token_type_t::FAT_ARROW));

        // What an arm binds is named in its pattern, never after its `=>`
        if (parser.peek_token_is(syntax::token_type_t::BW_OR)) {
            const auto open{parser.get_peek_token()};
            parser.advance();
            while (!parser.peek_token_is(syntax::token_type_t::BW_OR) &&
                   !parser.peek_token_is(syntax::token_type_t::END) &&
                   parser.get_peek_token().line == open.line) {
                parser.advance();
            }
            const bool closed{parser.peek_token_is(syntax::token_type_t::BW_OR)};
            // NOLINTBEGIN(bugprone-suspicious-stringview-data-usage): both pointers are into one
            // source
            const auto written{
                closed ? std::string_view{open.slice.data(),
                                          static_cast<usize>(parser.get_peek_token().slice.data() -
                                                             open.slice.data()) +
                                              1}
                       : std::string_view{"|x|"}};
            // NOLINTEND(bugprone-suspicious-stringview-data-usage)
            return make_syntax_err(stale_arm_capture_message(parser.get_ast(), patterns, written),
                                   syntax::error::ILLEGAL_CAPTURE,
                                   open);
        }

        // The resulting statement must be restricted like an if branch
        parser.advance();
        const auto consequence{TRY(parser.parse_restricted_statement(
            syntax::error::ILLEGAL_MATCH_ARM, syntax::semicolon_behavior::DISALLOW))};
        arms.emplace_back(std::move(patterns), consequence, trailing_comma, guard, is_unrolled);
        arm_idx += 1;

        // The lack of a comma must mean we're at the end of the arm list
        if (parser.peek_token_is(syntax::token_type_t::COMMA)) {
            parser.advance();
            // A comma right before `}` is a trailing comma: keep one arm per line.
            arms_force_break = parser.peek_token_is(syntax::token_type_t::RBRACE);
        } else {
            break;
        }
    }

    TRY(parser.expect_peek(syntax::token_type_t::RBRACE));
    return parser.add_expr<match_expr>(
        start_token, matcher, std::move(arms), catch_all_idx, is_comptime, arms_force_break, false);
}

namespace {

template <NodeData Expr>
[[nodiscard]] auto parse_prefix(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    const auto prefix_token{parser.get_current_token()};
    if (parser.peek_token_is(syntax::token_type_t::END)) {
        return make_syntax_err("Prefix expressions require an operand",
                               syntax::error::PREFIX_MISSING_OPERAND,
                               prefix_token);
    }
    // `^align(n) T` as a value is the pointer type, since nothing takes an address that way
    if constexpr (std::same_as<Expr, address_of_expr>) {
        if (prefix_token.type == syntax::token_type_t::CARET &&
            explicit_type::alignment_ahead(parser)) {
            const auto type{TRY(explicit_type::parse_aligned_pointer(parser, prefix_token, false))};
            return parser.add_expr<type_expr>(prefix_token, type);
        }
    }
    // `&'r T` is the reference type, since a region is never a value
    if constexpr (std::same_as<Expr, reference_expr>) {
        if (prefix_token.type == syntax::token_type_t::BW_AND &&
            parser.peek_token_is(syntax::token_type_t::REGION)) {
            const auto type{
                TRY(explicit_type::parse_region_reference(parser, prefix_token, false))};
            return parser.add_expr<type_expr>(prefix_token, type);
        }
    }
    parser.advance();

    const auto operand{TRY(parser.parse_expression(syntax::bind_precedence::PREFIX))};
    // Pointer/reference types are formed over a named type, never a type literal in place
    constexpr bool forms_type{std::same_as<Expr, reference_expr> ||
                              std::same_as<Expr, address_of_expr>};
    if constexpr (forms_type) { note_written_root(parser, operand); }
    if (forms_type && operand.template any<struct_expr, union_expr, enum_expr, interface_expr>()) {
        return make_syntax_err(
            "A struct, union, enum, or interface literal cannot take a type modifier",
            syntax::error::ILLEGAL_MODIFIED_TYPE_LITERAL,
            prefix_token);
    }
    return parser.add_expr<Expr>(prefix_token, operand);
}

} // namespace

#define MAKE_PREFIX_PARSER(Type)                                                             \
    auto Type::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> { \
        PROFILE_FINE_FUNCTION();                                                             \
        return parse_prefix<Type>(parser);                                                   \
    }

MAKE_PREFIX_PARSER(unary_expr)
MAKE_PREFIX_PARSER(reference_expr)
MAKE_PREFIX_PARSER(dereference_expr)
MAKE_PREFIX_PARSER(address_of_expr)

auto implicit_access_expr::parse(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();

    // We need to explicitly jump into the initializer expression here
    if (parser.peek_token_is(syntax::token_type_t::LBRACE)) {
        parser.advance();
        return initializer_expr::parse(parser, stdx::none);
    }

    // Otherwise it suffices to fall back to standard prefix parsing
    const auto prefix_token{parser.get_current_token()};
    if (parser.peek_token_is(syntax::token_type_t::END)) {
        return make_syntax_err("Prefix expressions require an operand",
                               syntax::error::PREFIX_MISSING_OPERAND,
                               prefix_token);
    }

    // A `.` with its name still to be written keeps its place, so analysis knows what it expects
    const auto& next{parser.get_peek_token()};
    const bool  named{next.type == syntax::token_type_t::IDENT ||
                      (is_keyword_member(next) && next.line == prefix_token.line)};
    if (parser.recovers() && !named) {
        parser.note_recovered(parser.peek_error(syntax::token_type_t::IDENT));
        parser.mark_cut_short();
        auto unnamed{prefix_token};
        unnamed.type = syntax::token_type_t::IDENT;
        const identifier_handle missing{
            parser.add_expr<identifier_expr>(unnamed, parser.get_ast().intern(""))};
        return parser.add_expr<implicit_access_expr>(prefix_token, missing);
    }

    parser.advance();
    // A trailing `(...)` for implicit calls are picked up by the enclosing Pratt loop.
    const identifier_handle operand{TRY(parse_member_name(parser))};
    return parser.add_expr<implicit_access_expr>(prefix_token, operand);
}

auto string_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    return parser.add_expr<string_expr>(
        start_token, parser.get_ast().intern(start_token.materialize_string()), start_token.slice);
}

namespace {

// A `packed struct(uN)` or `packed union(uN)` names its backing integer
[[nodiscard]] auto
parse_backing_type(ast::parser& parser, std::string_view keyword, bool is_extern, bool is_packed)
    -> stdx::result<stdx::option<explicit_type_id>, syntax::diagnostic> {
    if (!parser.peek_token_is(syntax::token_type_t::LPAREN)) { return stdx::none; }
    if (!is_packed || is_extern) {
        return make_syntax_err(
            fmt::format("Only a `packed {0}` can declare a backing integer", keyword),
            syntax::error::ILLEGAL_EXPLICIT_TYPE,
            parser.get_peek_token());
    }

    parser.advance(); // current == LPAREN
    const auto backing{TRY(explicit_type::parse(parser))};
    TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    return backing;
}

// Whether the peek token starts a field: its name with a `:` after it, behind an optional `mut`
[[nodiscard]] auto peek_names_field(ast::parser& parser) -> bool {
    using tt = syntax::token_type_t;
    if (!parser.peek_token_is(tt::IDENT) && !parser.peek_token_is(tt::MUT)) { return false; }
    const ast::parser::transaction lookahead{parser};
    if (parser.peek_token_is(tt::MUT)) { parser.advance(); }
    if (!parser.peek_token_is(tt::IDENT)) { return false; }
    parser.advance();
    return parser.peek_token_is(tt::COLON);
}

// Whether the peek token is the `extern` of a type, as in `extern struct { ... }` or `extern fn()`
[[nodiscard]] auto peek_opens_extern_type(ast::parser& parser) -> bool {
    using tt = syntax::token_type_t;
    if (!parser.peek_token_is(tt::EXTERN)) { return false; }
    const ast::parser::transaction lookahead{parser};
    parser.advance();
    return parser.peek_token_is(tt::STRUCT) || parser.peek_token_is(tt::UNION) ||
           parser.peek_token_is(tt::PACKED) || parser.peek_token_is(tt::FUNCTION);
}

// Whether the peek token opens something only a named struct's body holds
[[nodiscard]] auto peek_opens_named_body(ast::parser& parser) -> bool {
    using tt = syntax::token_type_t;
    if (peek_opens_extern_type(parser)) { return false; }
    return parser.peek_token_is(tt::BUILTIN_CFG) || parser.get_peek_token().is_member_token() ||
           peek_names_field(parser);
}

[[nodiscard]] auto mixed_struct_body(const syntax::token_t& at) -> stdx::err<syntax::diagnostic> {
    return make_syntax_err("A struct body cannot mix named fields and tuple elements",
                           syntax::error::ILLEGAL_TUPLE_BODY,
                           at);
}

struct tuple_elements {
    std::vector<explicit_type_id> types;
    bool                          force_break{false};
    bool                          spreads_pack{false};
};

// The element types of a tuple body, up to its `}`
[[nodiscard]] auto parse_tuple_elements(ast::parser& parser)
    -> stdx::result<tuple_elements, syntax::diagnostic> {
    using tt = syntax::token_type_t;
    tuple_elements elements;
    bool           more{true};
    while (!parser.peek_token_is(tt::RBRACE) && !parser.peek_token_is(tt::END)) {
        if (peek_names_field(parser)) { return mixed_struct_body(parser.get_peek_token()); }
        if (peek_opens_named_body(parser)) {
            return make_syntax_err("A tuple holds only its element types; declare members, "
                                   "attributes and `@cfg` groups on a named struct that wraps it",
                                   syntax::error::ILLEGAL_TUPLE_BODY,
                                   parser.get_peek_token());
        }
        if (!more) { break; }
        if (elements.spreads_pack) {
            return make_syntax_err("A pack spread must be a tuple's last element",
                                   syntax::error::PACK_EXPANSION_MISPLACED,
                                   parser.get_peek_token());
        }
        elements.types.emplace_back(TRY(explicit_type::parse(parser)));
        if (parser.peek_token_is(tt::ELLIPSIS)) {
            parser.advance();
            elements.spreads_pack = true;
        }
        if (parser.peek_token_is(tt::ASSIGN)) {
            return make_syntax_err("A tuple element cannot have a default value",
                                   syntax::error::ILLEGAL_TUPLE_BODY,
                                   parser.get_peek_token());
        }
        more = parser.peek_token_is(tt::COMMA);
        if (!more) { continue; }
        parser.advance();
        elements.force_break |= parser.peek_token_is(tt::RBRACE);
    }
    return elements;
}

} // namespace

auto struct_expr::parse(ast::parser& parser, bool is_extern, bool is_packed)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    auto       region_params{TRY(try_parse_region_params(parser))};
    const auto backing_type{TRY(parse_backing_type(parser, "struct", is_extern, is_packed))};
    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));
    std::vector<field>     fields;
    std::vector<cfg_group> cfg_groups;
    bool                   fields_force_break{false};
    tuple_elements         elements;
    while (!parser.peek_token_is(syntax::token_type_t::RBRACE) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        if (!peek_opens_named_body(parser)) {
            if (!fields.empty() || !cfg_groups.empty()) {
                return mixed_struct_body(parser.get_peek_token());
            }
            if (is_packed) {
                return make_syntax_err(
                    "A tuple cannot be `packed`", syntax::error::ILLEGAL_TUPLE_BODY, start_token);
            }
            elements           = TRY(parse_tuple_elements(parser));
            fields_force_break = elements.force_break;
            break;
        }
        if (parser.peek_token_is(syntax::token_type_t::BUILTIN_CFG)) {
            if (cfg_group_targets_members(parser)) { break; } // handled by parse_members
            parser.advance();                                 // current == @cfg
            cfg_groups.emplace_back(
                TRY(parse_aggregate_cfg_group<field>(parser, fields.size(), parse_struct_field)));
            if (parser.peek_token_is(syntax::token_type_t::COMMA)) { parser.advance(); }
            continue;
        }

        const auto doc_floor{parser.get_current_token().line};
        auto       access{access_level::FILE};
        bool       is_mutable{false};
        const auto take_mut{[&] {
            is_mutable = parser.peek_token_is(syntax::token_type_t::MUT);
            if (is_mutable) { parser.advance(); }
        }};
        if (parser.peek_token_is(syntax::token_type_t::AT_LBRACKET) &&
            attributes_precede_member(parser)) {
            break;
        }
        auto attributes{TRY(try_parse_field_attributes(parser))};

        if (parser.peek_token_is(syntax::token_type_t::PUBLIC)) {
            // Use a transaction to preserve the public modifier
            ast::parser::transaction transaction{parser};
            parser.advance();
            access = TRY(parser.parse_access());

            // With two modifiers a decl is required
            if (parser.get_peek_token().is_member_token()) { break; }

            // There must an ident here since pub is the only modifier
            transaction.commit();
            take_mut();
            TRY(parser.expect_peek(syntax::token_type_t::IDENT));

        } else if (parser.get_peek_token().is_member_token()) {
            break;
        } else {
            take_mut();
            TRY(parser.expect_peek(syntax::token_type_t::IDENT));
        }

        identifier_handle ident{TRY(identifier_expr::parse(parser))};
        parser.attach_member_doc(ident, doc_floor);
        TRY(parser.expect_peek(syntax::token_type_t::COLON));
        const auto type{TRY(explicit_type::parse(parser))};

        stdx::option<expr_handle> value;
        if (parser.peek_token_is(syntax::token_type_t::ASSIGN)) {
            parser.advance(2);
            value.emplace(TRY(parser.parse_expression()));
        }

        // The identifier holds public information to save space in the field
        if (access != access_level::FILE) { ident->set_token_type(mark_of(access)); }
        fields.emplace_back(ident, type, value, std::move(attributes), is_mutable);

        // No comma means that its the end or that there is a decl list starting
        const bool had_comma{parser.peek_token_is(syntax::token_type_t::COMMA)};
        if (had_comma) { parser.advance(); }
        // A trailing `///` is siphoned only now, on the name's line or the member's last
        parser.attach_member_doc(ident, doc_floor, parser.get_current_token().line);
        if (!had_comma) { break; }
        // A comma right before `}` is a trailing comma: keep one field per line.
        fields_force_break |= parser.peek_token_is(syntax::token_type_t::RBRACE);
    }

    std::vector<member_cfg_group> member_cfg_groups;
    std::vector<stmt_handle>      tests;
    auto members{TRY(parse_members(parser, start_token, member_cfg_groups, &tests))};
    TRY(parser.expect_body_end(start_token));
    return parser.add_expr<struct_expr>(start_token,
                                        std::move(fields),
                                        std::move(cfg_groups),
                                        std::move(members),
                                        std::move(member_cfg_groups),
                                        is_extern,
                                        is_packed,
                                        fields_force_break,
                                        std::move(tests),
                                        backing_type,
                                        std::move(elements.types),
                                        elements.spreads_pack,
                                        false,
                                        std::move(region_params));
}

auto parse_opaque(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    // A `{` after a signature's `opaque` opens the function's body
    if (!parser.peek_token_is(syntax::token_type_t::LBRACE) || parser.ends_type_expression()) {
        return identifier_expr::parse(parser);
    }

    const auto start_token{parser.get_current_token()};
    parser.advance();
    if (parser.peek_token_is(syntax::token_type_t::IDENT)) {
        return make_syntax_err("An opaque type has no fields; its body holds only declarations",
                               syntax::error::ILLEGAL_OPAQUE_BODY,
                               parser.get_peek_token());
    }

    std::vector<member_cfg_group> member_cfg_groups;
    std::vector<stmt_handle>      tests;
    auto members{TRY(parse_members(parser, start_token, member_cfg_groups, &tests))};
    TRY(parser.expect_body_end(start_token));
    return parser.add_expr<struct_expr>(start_token,
                                        std::vector<struct_expr::field>{},
                                        std::vector<struct_expr::cfg_group>{},
                                        std::move(members),
                                        std::move(member_cfg_groups),
                                        false,
                                        false,
                                        false,
                                        std::move(tests),
                                        stdx::option<explicit_type_id>{},
                                        std::vector<explicit_type_id>{},
                                        false,
                                        true);
}

auto union_expr::parse(ast::parser& parser, bool is_extern, bool is_packed)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    auto       region_params{TRY(try_parse_region_params(parser))};

    // A Ghoti union names its tag; `extern` and `packed` ones have none to name
    auto                           tag{tag_kind::NONE};
    stdx::option<explicit_type_id> tag_type;
    stdx::option<explicit_type_id> backing_type;
    if (is_extern) {
        if (parser.peek_token_is(syntax::token_type_t::LPAREN)) {
            return make_syntax_err("An `extern` union has no tag, so it cannot name one",
                                   syntax::error::ILLEGAL_UNION_TAG,
                                   parser.get_peek_token());
        }
    } else if (is_packed) {
        // A packed union has no tag, so its `(...)` names its backing integer instead
        const bool names_tag{[&] {
            if (!parser.peek_token_is(syntax::token_type_t::LPAREN)) { return false; }
            const ast::parser::transaction tx{parser};
            parser.advance();
            return parser.peek_token_is(syntax::token_type_t::ENUM);
        }()};
        if (names_tag) {
            return make_syntax_err("A `packed` union has no tag, so it cannot name one; its "
                                   "`(...)` names a backing integer",
                                   syntax::error::ILLEGAL_UNION_TAG,
                                   parser.get_peek_token());
        }
        backing_type = TRY(parse_backing_type(parser, "union", is_extern, is_packed));
    } else {
        if (!parser.peek_token_is(syntax::token_type_t::LPAREN)) {
            return make_syntax_err("A union names its tag: `union(enum)` for a tagged union, "
                                   "`union(MyEnum)` to tag it with an enum, `union(void)` for an "
                                   "untagged one, or `extern union` for the C layout",
                                   syntax::error::MISSING_UNION_TAG,
                                   start_token);
        }
        parser.advance(); // current == LPAREN
        const bool inferred{[&] {
            if (!parser.peek_token_is(syntax::token_type_t::ENUM)) { return false; }
            const ast::parser::transaction tx{parser};
            parser.advance();
            return parser.peek_token_is(syntax::token_type_t::RPAREN);
        }()};
        if (inferred) {
            parser.advance(); // current == ENUM
            tag = tag_kind::INFERRED;
        } else {
            tag_type.emplace(TRY(explicit_type::parse(parser)));
            tag = tag_kind::EXPLICIT;
        }
        TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    }

    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));
    std::vector<field>     fields;
    std::vector<cfg_group> cfg_groups;
    bool                   fields_force_break{false};
    while (!parser.peek_token_is(syntax::token_type_t::RBRACE) &&
           !parser.peek_token_is(syntax::token_type_t::END)) {
        if (parser.peek_token_is(syntax::token_type_t::BUILTIN_CFG)) {
            if (cfg_group_targets_members(parser)) { break; } // handled by parse_members
            parser.advance();                                 // current == @cfg
            cfg_groups.emplace_back(
                TRY(parse_aggregate_cfg_group<field>(parser, fields.size(), parse_union_field)));
            if (parser.peek_token_is(syntax::token_type_t::COMMA)) { parser.advance(); }
            continue;
        }
        if (parser.peek_token_is(syntax::token_type_t::AT_LBRACKET)
                ? attributes_precede_member(parser)
                : parser.get_peek_token().is_member_token()) {
            break;
        }

        const auto doc_floor{parser.get_current_token().line};
        auto       attributes{TRY(try_parse_field_attributes(parser))};
        TRY(parser.expect_peek(syntax::token_type_t::IDENT));
        const identifier_handle ident{TRY(identifier_expr::parse(parser))};
        parser.attach_member_doc(ident, doc_floor);

        TRY(parser.expect_peek(syntax::token_type_t::COLON));
        const auto type{TRY(explicit_type::parse(parser))};

        fields.emplace_back(ident, type, std::move(attributes));

        // No comma means that its the end or that there is a decl list starting
        const bool had_comma{parser.peek_token_is(syntax::token_type_t::COMMA)};
        if (had_comma) { parser.advance(); }
        // A trailing `///` is siphoned only now, on the name's line or the member's last
        parser.attach_member_doc(ident, doc_floor, parser.get_current_token().line);
        if (!had_comma) { break; }
        // A comma right before `}` is a trailing comma: keep one field per line.
        fields_force_break |= parser.peek_token_is(syntax::token_type_t::RBRACE);
    }

    std::vector<member_cfg_group> member_cfg_groups;
    std::vector<stmt_handle>      tests;
    auto members{TRY(parse_members(parser, start_token, member_cfg_groups, &tests))};
    TRY(parser.expect_body_end(start_token));

    // Validate here so that there aren't 3 errors spawning from an empty union with decls
    if (fields.empty() && cfg_groups.empty()) {
        return make_syntax_err("Unions must be declared with at least one field",
                               syntax::error::EMPTY_UNION,
                               start_token);
    }
    return parser.add_expr<union_expr>(start_token,
                                       std::move(fields),
                                       std::move(cfg_groups),
                                       std::move(members),
                                       std::move(member_cfg_groups),
                                       is_extern,
                                       is_packed,
                                       fields_force_break,
                                       tag,
                                       tag_type,
                                       std::move(tests),
                                       backing_type,
                                       std::move(region_params));
}

auto parse_modified_struct_or_union(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    const auto start_token{parser.get_current_token()};
    if (parser.current_token_is(syntax::token_type_t::EXTERN) &&
        parser.peek_token_is(syntax::token_type_t::FUNCTION)) {
        parser.advance();
        return function_expr::parse(parser, true);
    }

    bool is_extern{false};
    bool is_packed{false};

    while (true) {
        const auto current_tt{parser.get_current_token().type};
        if (current_tt == syntax::token_type_t::EXTERN) {
            is_extern = true;
        } else if (current_tt == syntax::token_type_t::PACKED) {
            is_packed = true;
        } else {
            break;
        }

        if (parser.peek_token_is(syntax::token_type_t::EXTERN) ||
            parser.peek_token_is(syntax::token_type_t::PACKED)) {
            parser.advance();
        } else {
            break;
        }
    }

    if (parser.peek_token_is(syntax::token_type_t::STRUCT)) {
        parser.advance();
        return struct_expr::parse(parser, is_extern, is_packed);
    }

    if (parser.peek_token_is(syntax::token_type_t::UNION)) {
        parser.advance();
        return union_expr::parse(parser, is_extern, is_packed);
    }

    return make_syntax_err("Expected `struct` or `union` after declaration modifiers",
                           syntax::error::ILLEGAL_EXPLICIT_TYPE,
                           start_token);
}

auto while_loop_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    return parse(parser, false);
}

auto while_loop_expr::parse(ast::parser& parser, bool is_unrolled)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    // Conditions have to be surrounded by parentheses
    TRY(parser.expect_peek(syntax::token_type_t::LPAREN));
    parser.advance();
    if (parser.current_token_is(syntax::token_type_t::RPAREN)) {
        return make_syntax_err("While loops must have a corresponding condition",
                               syntax::error::WHILE_MISSING_CONDITION,
                               start_token);
    }

    const auto errors_before{parser.recovered_errors()};
    const auto condition{TRY(parse_compile_time_expression(parser, is_unrolled))};
    if (parser.cuts_header(syntax::token_type_t::RPAREN)) {
        return parser.header_alone(
            parser.peek_error(syntax::token_type_t::RPAREN), condition, errors_before);
    }
    TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    const auto payload_capture{TRY(try_parse_capture(parser))};

    // Continuation expression is optional and is handled as in zig
    stdx::option<expr_handle> continuation;
    if (parser.peek_token_is(syntax::token_type_t::COLON)) {
        const auto continuation_start{parser.get_current_token()};
        parser.advance();
        TRY(parser.expect_peek(syntax::token_type_t::LPAREN));

        // Consume again to look at the actual expr start
        parser.advance();
        if (parser.current_token_is(syntax::token_type_t::RPAREN)) {
            return make_syntax_err("Continuation expression was expected but not found",
                                   syntax::error::EMPTY_WHILE_CONTINUATION,
                                   continuation_start);
        }

        continuation.emplace(TRY(parser.parse_expression()));
        if (parser.cuts_header(syntax::token_type_t::RPAREN)) {
            return parser.header_alone(
                parser.peek_error(syntax::token_type_t::RPAREN), *continuation, errors_before);
        }
        TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    }

    // Loops must have a well formed block and may have an alternate in non-break cases
    if (parser.cuts_header(syntax::token_type_t::LBRACE)) {
        return parser.header_alone(parser.peek_error(syntax::token_type_t::LBRACE),
                                   continuation.value_or(condition),
                                   errors_before);
    }
    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));
    const block_handle block{
        wrap_captured_block(parser, payload_capture, TRY(block_stmt::parse(parser)), is_unrolled)};
    capturing_alternate non_break;
    if (is_unrolled) {
        if (parser.peek_token_is(syntax::token_type_t::ELSE)) {
            return make_syntax_err("`unroll while` cannot have an `else`/non-break clause",
                                   syntax::error::UNROLLED_LOOP_HAS_ELSE,
                                   parser.get_peek_token());
        }
    } else {
        non_break = TRY(try_parse_capturing_alternate(
            parser, payload_capture.has_value(), syntax::error::ILLEGAL_LOOP_NON_BREAK));
        if (non_break.body) {
            non_break.body =
                wrap_captured_body(parser, non_break.capture, *non_break.body, false, false);
        }
    }
    return parser.add_expr<while_loop_expr>(start_token,
                                            condition,
                                            continuation,
                                            block,
                                            non_break.body,
                                            is_unrolled,
                                            payload_capture,
                                            non_break.capture);
}

auto parse_member_block(ast::parser& parser, std::vector<member_cfg_group>& cfg_groups)
    -> stdx::result<member_list, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    using tt = syntax::token_type_t;
    TRY(parser.expect_peek(tt::LBRACE));
    const auto opener{parser.get_current_token()};

    auto members{TRY(parse_members(parser, opener, cfg_groups, nullptr))};
    TRY(parser.expect_body_end(opener));
    return members;
}

auto interface_expr::parse(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    using tt = syntax::token_type_t;
    const auto start_token{parser.get_current_token()};

    std::vector<explicit_type_id> requirements;
    if (parser.peek_token_is(tt::COLON)) {
        parser.advance(); // current == :
        do {
            if (!requirements.empty()) { parser.advance(); } // current == +
            requirements.emplace_back(TRY(parse_interface_bound(parser)));
        } while (parser.peek_token_is(tt::PLUS));
    }
    TRY(parser.expect_peek(tt::LBRACE));

    std::vector<assoc_type>  assoc_types;
    std::vector<assoc_const> assoc_consts;
    std::vector<method>      methods;
    std::vector<cfg_group>   cfg_groups;

    // One member, which joins the list of its kind and is named to the `@cfg` arm it may be in
    const auto parse_item{[&](ast::parser&) -> stdx::result<identifier_handle, syntax::diagnostic> {
        const auto                   doc_floor{parser.get_current_token().line};
        stdx::option<attribute_list> attributes;
        if (parser.peek_token_is(tt::AT_LBRACKET)) {
            parser.advance();
            attributes.emplace(TRY(parse_attribute_list(parser)));
        }

        const auto access{TRY(try_parse_access(parser))};
        const bool is_pub{access != access_level::FILE};

        const auto is_method{parser.peek_token_is(tt::CONSTANT)};
        const bool only_gates{attributes &&
                              std::ranges::all_of(attributes->items, [](const auto& item) {
                                  return item.kind == attribute_kind::CFG;
                              })};
        if (attributes && !is_method && !only_gates) {
            return make_syntax_err("Only `@[cfg(...)]` may be applied to an associated type",
                                   syntax::error::MISPLACED_ATTRIBUTES,
                                   parser.get_peek_token());
        }

        if (parser.peek_token_is(tt::CONSTANT)) {
            parser.advance(); // current == const
            TRY(parser.expect_peek(tt::IDENT));
            const auto        name_token{parser.get_current_token()};
            identifier_handle name{TRY(identifier_expr::parse(parser))};
            parser.attach_member_doc(name, doc_floor);

            if (parser.peek_token_is(tt::ASSIGN)) {
                parser.advance(); // current == =
                stdx::option<function_kind> kind;
                if (kinded_function_ahead(parser)) {
                    parser.advance(); // current == async / gen
                    kind = kind_at(parser);
                    if (kind == function_kind::ASYNC_GEN) { parser.advance(); } // current == gen
                }
                TRY(parser.expect_peek(tt::FUNCTION));
                parser.arm_signature_defaults();
                const auto signature{TRY(function_expr::parse(parser))};
                if (kind) { parser.get_ast().get_as_mut<function_expr>(*signature).kind = *kind; }
                if (is_pub) { name->set_token_type(mark_of(access)); }
                methods.emplace_back(method{name, signature, std::move(attributes)});

                // A call leaving defaults off reaches a default method every implementor shares
                for (auto wrapper :
                     TRY(build_default_wrappers(parser,
                                                function_handle{signature},
                                                name_token,
                                                parser.get_ast().get_as<identifier_expr>(name).name,
                                                true))) {
                    if (is_pub) { wrapper.name->set_token_type(mark_of(access)); }
                    methods.emplace_back(method{wrapper.name, wrapper.fn, stdx::none});
                }
            } else if (attributes && !only_gates) {
                return make_syntax_err("Only `@[cfg(...)]` may be applied to an associated `const`",
                                       syntax::error::MISPLACED_ATTRIBUTES,
                                       parser.get_current_token());
            } else if (parser.peek_token_is(tt::COLON)) {
                if (is_pub) {
                    return make_syntax_err("Associated `const`s may not be marked `pub`",
                                           syntax::error::ILLEGAL_INTERFACE_MEMBER,
                                           parser.get_current_token());
                }
                parser.advance(); // current == :
                const auto                annotation{TRY(explicit_type::parse(parser))};
                stdx::option<expr_handle> default_value;
                if (parser.peek_token_is(tt::ASSIGN)) {
                    parser.advance(2);
                    default_value.emplace(TRY(parser.parse_expression()));
                }
                assoc_consts.emplace_back<assoc_const>(
                    {name, annotation, default_value, std::move(attributes)});
            } else {
                return make_syntax_err(
                    "Interface members must be `const name = fn(...)` or `const N: T`",
                    syntax::error::ILLEGAL_INTERFACE_MEMBER,
                    parser.get_peek_token());
            }
            TRY(parser.expect_semicolon());
            parser.attach_member_doc(name, doc_floor); // a trailing `///` is siphoned only now
            return name;
        }
        if (!is_pub && parser.peek_token_is(tt::IDENT)) {
            parser.advance(); // current == Name
            const identifier_handle name{TRY(identifier_expr::parse(parser))};
            parser.attach_member_doc(name, doc_floor);
            TRY(parser.expect_peek(tt::COLON));
            const auto annotation{TRY(explicit_type::parse(parser))};

            stdx::option<explicit_type_id> default_type;
            if (parser.peek_token_is(tt::ASSIGN)) {
                parser.advance();
                default_type.emplace(TRY(explicit_type::parse(parser)));
            }
            assoc_types.emplace_back<assoc_type>(
                {name, annotation, default_type, std::move(attributes)});
            TRY(parser.expect_semicolon());
            parser.attach_member_doc(name, doc_floor);
            return name;
        }
        return make_syntax_err("Illegal interface member",
                               syntax::error::ILLEGAL_INTERFACE_MEMBER,
                               parser.get_peek_token());
    }};

    while (!parser.peek_token_is(tt::RBRACE) && !parser.peek_token_is(tt::END)) {
        if (parser.peek_token_is(tt::BUILTIN_CFG)) {
            parser.advance(); // current == @cfg
            const auto position{methods.size()};
            cfg_groups.emplace_back(
                TRY(parse_aggregate_cfg_group<identifier_handle>(parser, position, parse_item)));
            continue;
        }
        TRY(parse_item(parser));
    }

    TRY(parser.expect_peek(tt::RBRACE));
    return parser.add_expr<interface_expr>(start_token,
                                           std::move(assoc_types),
                                           std::move(assoc_consts),
                                           std::move(methods),
                                           std::move(requirements),
                                           std::move(cfg_groups));
}

auto type_expr::parse_dyn(ast::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    const auto type{TRY(parse_dyn_type(parser, start_token, type_modifier{}))};
    return parser.add_expr<type_expr>(start_token, type);
}

auto default_wrapper_name(std::string_view fn_name, usize kept) -> std::string {
    return fmt::format("__ghoti_{}@default{}", fn_name, kept);
}

auto wrapped_name(std::string_view name) noexcept -> stdx::option<std::string_view> {
    static constexpr std::string_view PREFIX{"__ghoti_"};
    const auto                        at{name.rfind("@default")};
    if (!name.starts_with(PREFIX) || at == std::string_view::npos || at < PREFIX.size()) {
        return stdx::none;
    }
    return stdx::string::substr(name, PREFIX.size(), at - PREFIX.size());
}

namespace {

// A replayed parameter list with the return type after it, which a wrapper needs when it can't
// infer one (an interface method's must be spelled out for `dyn`)
[[nodiscard]] auto parse_signature_again(ast::parser& parser)
    -> stdx::result<std::pair<function_header, explicit_type_id>, syntax::diagnostic> {
    const ast::parser::function_scope fn_scope{parser};
    DISCARD(TRY(try_parse_region_params(parser)));
    auto header{TRY(parse_function_header(parser))};
    DISCARD(TRY(try_parse_callconv(parser)));
    TRY(parser.expect_peek(syntax::token_type_t::COLON));
    const auto return_type{TRY([&] {
        const ast::parser::impl_sugar_scope impl_sugar{parser};
        return explicit_type::parse(parser, true);
    }())};
    return std::pair{std::move(header), return_type};
}

} // namespace

auto build_default_wrappers(ast::parser&           parser,
                            function_handle        fn_handle,
                            const syntax::token_t& name_token,
                            std::string_view       fn_name,
                            bool                   keep_return_type)
    -> stdx::result<std::vector<default_wrapper>, syntax::diagnostic> {
    using tt = syntax::token_type_t;
    std::vector<default_wrapper> wrappers;
    const auto                   fn_start{parser.defaulted_function_start(*fn_handle)};
    if (!fn_start || !parser.synthesizes_default_wrappers()) { return wrappers; }

    auto&       ast{parser.get_ast()};
    const auto& fn{ast.get_as<function_expr>(fn_handle)};
    const auto  first_default{
        std::ranges::find_if(fn.parameters, [](const function_expr::parameter& p) {
            return p.default_value.has_value();
        })};

    // Spanning just the declaration's name, where the LSP already points for it
    const auto ident{[&](std::string_view name) -> identifier_handle {
        return identifier_handle{
            ast.add_node(name_token, name_token, identifier_expr{ast.intern(name)})};
    }};
    // A discarded `_` still has to be passed along, so it gets a name the source can't spell
    const auto param_name{[&](const function_expr::parameter& p, usize index) -> std::string {
        if (p.name.is<identifier_expr>()) {
            return std::string{ast.get_as<identifier_expr>(p.name).name};
        }
        return fmt::format("_@{}", index);
    }};

    const auto first_index{static_cast<usize>(first_default - fn.parameters.begin())};
    for (usize kept{first_index}; kept < fn.parameters.size(); ++kept) {
        if (fn.parameters[kept].is_pack) { break; }
        auto [header, return_type]{
            TRY(parser.replay_from(*fn_start, [&] { return parse_signature_again(parser); }))};

        std::vector<function_expr::parameter> params;
        std::vector<stmt_handle>              body;
        std::vector<call_expr::argument>      args;
        for (usize i{0}; i < header.parameters.size(); ++i) {
            auto&       param{header.parameters[i]};
            const auto& original{fn.parameters[i]};
            if (param.is_pack) { continue; }
            const auto name{param_name(param, i)};
            if (i < kept) {
                param.default_value.reset();
                param.is_comptime         = original.is_comptime;
                param.is_comptime_written = original.is_comptime_written;
                if (!param.name.is<identifier_expr>()) {
                    param.name = discardable_ident_handle{ident(name)};
                }
                params.emplace_back(param);
            } else {
                // A `type` is always compile-time, `comptime` written or not
                const bool compile_time{original.is_comptime || param.spells_type()};
                const auto binding{compile_time ? decl_modifiers::COMPTIME : decl_modifiers::LET};
                body.emplace_back(parser.add_node<stmt_handle, decl_stmt>(
                    name_token,
                    ident(name),
                    stdx::option<explicit_type_id>{param.explicit_type},
                    param.default_value,
                    binding,
                    stdx::none,
                    stdx::none,
                    stdx::none));
            }
            args.emplace_back(expr_handle{ident(name)});
        }
        std::erase_if(header.impl_bounds,
                      [&](const function_expr::impl_bound& b) { return b.param_index >= kept; });

        expr_handle callee{ident(fn_name)};
        if (header.self) {
            const auto self_name{ast.get_as<identifier_expr>(header.self->name).name};
            callee = parser.add_expr<dot_expr>(
                name_token, expr_handle{ident(self_name)}, ident(fn_name));
        }
        const auto arg_count{args.size()};
        const auto call{parser.add_expr<call_expr>(
            name_token, callee, std::move(args), false, std::vector<bool>(arg_count, false))};
        body.emplace_back(
            parser.add_stmt<return_stmt>(name_token, stdx::option<expr_handle>{call}));

        const bool makes_type{fn.explicit_return_type.get_token_type() == tt::TYPE_TYPE};
        if (!keep_return_type && !makes_type) {
            // A declaration's wrapper infers its result as a defaulted param may name it
            const syntax::token_t auto_token{
                tt::AUTO_TYPE, "auto", name_token.line, name_token.column};
            return_type = parser.add_type<identifier_expr>(
                auto_token, type_modifier{}, identifier_expr{"auto"});
        }
        const auto wrapper{parser.add_expr<function_expr>(
            name_token,
            header.self,
            std::move(params),
            return_type,
            block_handle{parser.add_stmt<block_stmt>(name_token, std::move(body), false)},
            false,
            false,
            false,
            calling_convention::AUTO,
            false,
            false,
            std::move(header.impl_bounds))};
        ast.get_as_mut<function_expr>(*wrapper).region_params = fn.region_params;
        wrappers.emplace_back<default_wrapper>({
            .kept = kept,
            .name = ident(default_wrapper_name(fn_name, kept)),
            .fn   = function_handle{wrapper},
        });
    }
    return wrappers;
}

auto parameter_name(const AST& ast, const function_expr::parameter& param) -> std::string_view {
    if (!param.name.is<identifier_expr>()) { return {}; }
    return ast.get_as<identifier_expr>(param.name).name;
}

} // namespace ghoti::ast
