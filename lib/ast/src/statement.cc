#include "ast/statement.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/fixed/enum_map.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "ast/ast.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/parser.hh"
#include "ast/primitive.hh"
#include "ast/region.hh"
#include "ast/type.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "syntax/error.hh"
#include "syntax/precedence.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::ast {

auto block_stmt::parse(ast::parser& parser, bool is_comptime)
    -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto                       start_token{parser.get_current_token()};
    const ast::parser::pattern_scope plain_scope{parser, false};
    const ast::parser::block_scope   block_scope{parser};

    if (is_comptime && parser.current_token_is(syntax::token_type_t::COMPTIME)) {
        TRY(parser.expect_peek(syntax::token_type_t::LBRACE));
    }

    statements_t                          statements;
    const ast::parser::compile_time_scope cx_scope{parser, is_comptime};
    while (!parser.at_body_end(start_token)) {
        parser.advance();
        const auto statement_start{parser.mark_statement()};
        auto       statement{parser.parse_statement()};
        if (!statement) {
            if (!statement_start) { return stdx::err{std::move(statement.error())}; }
            statements.emplace_back(
                parser.abandoned_statement(*statement_start, std::move(statement.error())));
            continue;
        }
        statements.emplace_back(*statement);
        parser.append_synthesized(statements);
    }
    TRY(parser.expect_body_end(start_token));

    return parser.add_stmt<block_stmt>(start_token, std::move(statements), is_comptime);
}

auto break_stmt::parse(ast::parser& parser, syntax::semicolon_behavior behavior)
    -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    // Labels are optional
    stdx::option<identifier_handle> label;
    if (parser.peek_token_is(syntax::token_type_t::COLON)) {
        parser.advance();
        TRY(parser.expect_peek(syntax::token_type_t::IDENT));
        label.emplace(TRY(identifier_expr::parse(parser)));
    }

    // Values can be present but must be associated with a label
    stdx::option<expr_handle> value;
    if (!parser.peek_token_is(syntax::token_type_t::END) &&
        !parser.peek_token_is(syntax::token_type_t::SEMICOLON) &&
        (behavior != syntax::semicolon_behavior::DISALLOW ||
         (!parser.peek_token_is(syntax::token_type_t::COMMA) &&
          !parser.peek_token_is(syntax::token_type_t::RBRACE)))) {
        parser.advance();
        value.emplace(TRY(parser.parse_expression()));
    }

    if (value && !label) {
        return make_syntax_err("Valued break statements must be labeled",
                               syntax::error::VALUED_BREAK_MISSING_LABEL,
                               start_token);
    }
    if (behavior == syntax::semicolon_behavior::REQUIRE) {
        TRY(parser.expect_semicolon());
    } else if (behavior == syntax::semicolon_behavior::ALLOWED &&
               parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
        parser.advance();
    }
    return parser.add_stmt<break_stmt>(start_token, label, value);
}

namespace {

// Parses a `@cfg` arm body: either a braced `{ <item>* }` group or a single bare item
[[nodiscard]] auto parse_cfg_arm(ast::parser& parser, stdx::option<expr_handle> predicate)
    -> stdx::result<cfg_stmt::arm, syntax::diagnostic> {
    using syntax::token_type_t;
    cfg_stmt::arm arm{.predicate = predicate, .items = {}, .close = stdx::none};

    if (parser.current_token_is(token_type_t::LBRACE)) {
        while (!parser.peek_token_is(token_type_t::RBRACE) &&
               !parser.peek_token_is(token_type_t::END)) {
            parser.advance();
            if (parser.current_token_is(token_type_t::SEMICOLON)) { continue; }
            arm.items.emplace_back(TRY(parser.parse_statement()));
            parser.append_synthesized(arm.items);
        }
        TRY(parser.expect_peek(token_type_t::RBRACE));
        const auto& close{parser.get_current_token()};
        arm.close.emplace(close.line, close.column);
    } else {
        arm.items.emplace_back(TRY(parser.parse_statement()));
        parser.append_synthesized(arm.items);
    }
    return arm;
}

} // namespace

auto cfg_stmt::parse(ast::parser& parser) -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    using syntax::token_type_t;
    const auto start_token{parser.get_current_token()};

    std::vector<arm> arms;

    const auto predicate{TRY(parser.parse_cfg_predicate())};
    // `@cfg(predicate);` gates the whole file, and the parser gives it the statements after it
    if (parser.peek_token_is(token_type_t::SEMICOLON)) {
        if (!parser.starts_file(start_token)) {
            return make_syntax_err("A file's `@cfg(...);` must come before everything else in it",
                                   syntax::error::MISPLACED_FILE_CFG,
                                   start_token);
        }
        parser.advance();
        arms.emplace_back(arm{.predicate = predicate, .items = {}, .close = stdx::none});
        return parser.add_stmt<cfg_stmt>(start_token, std::move(arms), true);
    }
    parser.advance();
    arms.emplace_back(TRY(parse_cfg_arm(parser, predicate)));

    while (parser.peek_token_is(token_type_t::ELSE)) {
        parser.advance(); // current = else
        if (parser.peek_token_is(token_type_t::BUILTIN_CFG)) {
            parser.advance(); // current = @cfg
            const auto else_predicate{TRY(parser.parse_cfg_predicate())};
            parser.advance();
            arms.emplace_back(TRY(parse_cfg_arm(parser, else_predicate)));
        } else {
            parser.advance(); // current = body's first token
            arms.emplace_back(TRY(parse_cfg_arm(parser, stdx::none)));
            break; // a predicate-less `else` terminates the chain
        }
    }

    return parser.add_stmt<cfg_stmt>(start_token, std::move(arms));
}

auto continue_stmt::parse(ast::parser& parser, syntax::semicolon_behavior behavior)
    -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    // Labels are optional
    stdx::option<identifier_handle> label;
    if (parser.peek_token_is(syntax::token_type_t::COLON)) {
        parser.advance();
        TRY(parser.expect_peek(syntax::token_type_t::IDENT));
        label.emplace(TRY(identifier_expr::parse(parser)));
    }

    // Values can never be present in a continue
    if (!parser.peek_token_is(syntax::token_type_t::END) &&
        !parser.peek_token_is(syntax::token_type_t::SEMICOLON) &&
        (behavior != syntax::semicolon_behavior::DISALLOW ||
         (!parser.peek_token_is(syntax::token_type_t::COMMA) &&
          !parser.peek_token_is(syntax::token_type_t::RBRACE)))) {
        return make_syntax_err("Continue statements may only contain labels",
                               syntax::error::VALUED_CONTINUE,
                               start_token);
    }

    if (behavior == syntax::semicolon_behavior::REQUIRE) {
        TRY(parser.expect_peek(syntax::token_type_t::SEMICOLON));
    } else if (behavior == syntax::semicolon_behavior::ALLOWED &&
               parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
        parser.advance();
    }
    return parser.add_stmt<continue_stmt>(start_token, label);
}

namespace {

using modifier_mapping = std::pair<syntax::token_type_t, decl_modifiers>;
constexpr auto LEGAL_MODIFIERS{
    stdx::fixed::enum_map<syntax::token_type_t, stdx::option<decl_modifiers>>::from(
        stdx::none,
        modifier_mapping{syntax::token_type_t::LET, decl_modifiers::LET},
        modifier_mapping{syntax::token_type_t::CONSTANT, decl_modifiers::COMPTIME},
        modifier_mapping{syntax::token_type_t::COMPTIME, decl_modifiers::COMPTIME},
        modifier_mapping{syntax::token_type_t::PUBLIC, decl_modifiers::PUBLIC},
        modifier_mapping{syntax::token_type_t::EXTERN, decl_modifiers::EXTERN},
        modifier_mapping{syntax::token_type_t::EXPORT, decl_modifiers::EXPORT},
        modifier_mapping{syntax::token_type_t::THREADLOCAL, decl_modifiers::THREADLOCAL},
        modifier_mapping{syntax::token_type_t::WEAK, decl_modifiers::WEAK})};

[[nodiscard]] constexpr auto modifier_of(access_level level) noexcept -> decl_modifiers {
    switch (level) {
    case access_level::MODULE:     return decl_modifiers::PUBLIC_MODULE;
    case access_level::PACKAGE:    return decl_modifiers::PUBLIC_PACKAGE;
    case access_level::EVERYWHERE: return decl_modifiers::PUBLIC;
    case access_level::FILE:       break;
    }
    return {};
}

[[nodiscard]] constexpr auto validate_modifiers(decl_modifiers modifiers) noexcept
    -> stdx::option<std::string> {
    const auto binding_bits{modifiers &
                            (decl_modifiers::MUT | decl_modifiers::LET | decl_modifiers::COMPTIME)};
    const auto binding_count{std::popcount(std::to_underlying(binding_bits))};
    // `comptime let mut` is the one legal pair: a mutable compile-time local
    const auto is_comptime_mut{binding_bits == (decl_modifiers::MUT | decl_modifiers::COMPTIME)};
    if (binding_count != 1 && !is_comptime_mut) {
        return fmt::format("Exactly one of 'const', 'let' or 'let mut' may be used; found {}",
                           binding_count);
    }

    const auto abi_count{std::popcount(
        std::to_underlying(modifiers & (decl_modifiers::EXTERN | decl_modifiers::EXPORT)))};
    if (abi_count > 1) {
        return fmt::format("At most one ABI-related modifier may be used; found {}", abi_count);
    }
    return stdx::none;
}

struct binding_args {
    stdx::option<string_handle> first;  // extern: library; export: exported name
    stdx::option<string_handle> second; // extern: link name; unused for export
};

// Parses an optional `("a")` or `("a", "b")` suffix after an `extern`/`export` token.
[[nodiscard]] auto try_parse_binding_args(ast::parser& parser, bool allow_second)
    -> stdx::result<binding_args, syntax::diagnostic> {
    binding_args out;
    if (!parser.peek_token_is(syntax::token_type_t::LPAREN)) { return out; }

    const auto parse_string{
        [&](std::string_view what) -> stdx::result<string_handle, syntax::diagnostic> {
            TRY(parser.expect_peek(syntax::token_type_t::STRING));
            const auto handle{TRY(string_expr::parse(parser))};
            if (parser.get_node<string_expr>(*handle).value.empty()) {
                return make_syntax_err(fmt::format("{} may not be empty", what),
                                       syntax::error::EMPTY_EXTERN_TARGET,
                                       parser.get_span_of(*handle));
            }
            return handle;
        }};

    parser.advance();
    out.first.emplace(TRY(parse_string(allow_second ? "Extern target" : "Exported name")));
    if (allow_second && parser.peek_token_is(syntax::token_type_t::COMMA)) {
        parser.advance();
        out.second.emplace(TRY(parse_string("Link name")));
    }
    TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    return out;
}

} // namespace

auto decl_stmt::parse(ast::parser& parser) -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto                   statement_start{parser.mark_statement()};
    const auto                   span_start{parser.get_current_token()};
    const auto                   attributes_start{source_info<syntax::token_t>::get(span_start)};
    stdx::option<attribute_list> attributes;
    if (parser.current_token_is(syntax::token_type_t::AT_LBRACKET)) {
        attributes.emplace(TRY(parse_attribute_list(parser)));
        // An import takes a list too, which says how what it brings in is linked
        if (parser.peek_token_is(syntax::token_type_t::IMPORT)) {
            parser.advance();
            return import_stmt::parse(parser, std::move(attributes), attributes_start);
        }
        // So does an impl, which `@[testing]` or `@[cfg(...)]` can leave out
        if (parser.peek_token_is(syntax::token_type_t::IMPL)) {
            parser.advance();
            return impl_stmt::parse(parser, std::move(attributes), attributes_start);
        }
        if (!LEGAL_MODIFIERS[parser.get_peek_token().type]) {
            return make_syntax_err("An attribute list must precede a declaration, an import or "
                                   "an impl",
                                   syntax::error::MISPLACED_ATTRIBUTES,
                                   parser.get_peek_token());
        }
        parser.advance();
        if (parser.current_token_is(syntax::token_type_t::PUBLIC) && parser.at_public_import()) {
            return import_stmt::parse(parser, std::move(attributes), attributes_start);
        }
    }

    const auto start_token{parser.get_current_token()};
    auto       modifiers{LEGAL_MODIFIERS[start_token.type].value()};

    stdx::option<string_handle> extern_target;
    stdx::option<string_handle> link_name;

    const auto parse_binding_for{[&](decl_modifiers m) -> stdx::result<void, syntax::diagnostic> {
        if (m == decl_modifiers::EXTERN) {
            const auto args{TRY(try_parse_binding_args(parser, true))};
            extern_target = args.first;
            if (args.second) { link_name = args.second; }
        } else if (m == decl_modifiers::EXPORT) {
            const auto args{TRY(try_parse_binding_args(parser, false))};
            if (args.first) { link_name = args.first; }
        }
        return {};
    }};

    // `let mut` is one binding form, and `comptime` only ever introduces `let mut`
    const auto parse_binding_form{[&](decl_modifiers& m) -> stdx::result<void, syntax::diagnostic> {
        if (parser.current_token_is(syntax::token_type_t::LET) &&
            parser.peek_token_is(syntax::token_type_t::MUT)) {
            parser.advance();
            m = decl_modifiers::MUT;
        } else if (parser.current_token_is(syntax::token_type_t::COMPTIME)) {
            const auto comptime_token{parser.get_current_token()};
            TRY(parser.expect_peek(syntax::token_type_t::LET));
            if (!parser.peek_token_is(syntax::token_type_t::MUT)) {
                return make_syntax_err("A 'comptime let' is spelled 'const'",
                                       syntax::error::ILLEGAL_DECL_MODIFIERS,
                                       comptime_token);
            }
            parser.advance();
            m = decl_modifiers::COMPTIME | decl_modifiers::MUT;
        } else if (parser.current_token_is(syntax::token_type_t::PUBLIC)) {
            m = modifier_of(TRY(parser.parse_access()));
        }
        return {};
    }};

    TRY(parse_binding_form(modifiers));
    TRY(parse_binding_for(modifiers));

    stdx::option<decl_modifiers> current_modifier;
    while ((current_modifier = LEGAL_MODIFIERS[parser.get_peek_token().type])) {
        parser.advance();
        const auto modifier_token{parser.get_current_token()};
        TRY(parse_binding_form(*current_modifier));
        constexpr auto binding_bits{decl_modifiers::MUT | decl_modifiers::LET |
                                    decl_modifiers::COMPTIME};
        const bool     second_binding{(modifiers & binding_bits) != decl_modifiers{} &&
                                      (*current_modifier & binding_bits) != decl_modifiers{}};
        if (second_binding) {
            return make_syntax_err(
                "Exactly one of 'const', 'let' or 'let mut' may be used; found 2",
                syntax::error::ILLEGAL_DECL_MODIFIERS,
                modifier_token);
        }
        const bool second_level{(modifiers & ACCESS_MODIFIERS) != decl_modifiers{} &&
                                (*current_modifier & ACCESS_MODIFIERS) != decl_modifiers{}};
        if (second_level || (modifiers & *current_modifier) != decl_modifiers{}) {
            return make_syntax_err("Declaration modifiers may only be used once in any order",
                                   syntax::error::DUPLICATE_DECL_MODIFIER,
                                   parser.get_current_token());
        }
        modifiers |= *current_modifier;

        TRY(parse_binding_for(*current_modifier));
    }

    if (auto msg{validate_modifiers(modifiers)}) {
        syntax::diagnostic error{
            std::move(msg), syntax::error::ILLEGAL_DECL_MODIFIERS, start_token};
        // A declaration with no binding keyword takes whichever one it means
        if ((modifiers & (decl_modifiers::MUT | decl_modifiers::LET | decl_modifiers::COMPTIME)) ==
            decl_modifiers{}) {
            const auto at{source_span::point({start_token.line, start_token.column})};
            for (const std::string_view keyword : {"const", "let", "let mut"}) {
                error.with_fix(fmt::format("Add '{}'", keyword),
                               {{.span = at, .replacement = fmt::format("{} ", keyword)}});
            }
        }
        return stdx::err{std::move(error)};
    }

    if (starts_destructure_pattern(parser)) {
        if (attributes) {
            return make_syntax_err("A destructuring declaration can't take attributes",
                                   syntax::error::MISPLACED_ATTRIBUTES,
                                   span_start);
        }
        return parse_destructure(
            parser, start_token, source_info<syntax::token_t>::get(span_start), modifiers);
    }

    TRY(parser.expect_peek(syntax::token_type_t::IDENT));
    const auto              decl_name_token{parser.get_current_token()};
    const identifier_handle decl_name{TRY(identifier_expr::parse(parser))};

    stdx::option<explicit_type_id> decl_type;
    stdx::option<expr_handle>      decl_value;
    const auto parse_type_and_value{[&] -> stdx::result<void, syntax::diagnostic> {
        const auto [type, value_initialized]{TRY(explicit_type::parse_opt_init(parser))};
        decl_type = type;
        if (value_initialized) {
            const bool is_comptime_decl{modifiers_has(modifiers, decl_modifiers::COMPTIME)};
            if (is_comptime_decl && parser.current_token_is(syntax::token_type_t::FUNCTION)) {
                parser.arm_comptime_param_inference();
            }
            const bool is_const{is_comptime_decl && !modifiers_has(modifiers, decl_modifiers::MUT)};
            const ast::parser::compile_time_scope cx_scope{parser, is_comptime_decl, is_const};
            decl_value.emplace(TRY(parser.parse_expression()));

            // If there is a value, then there cannot be an extern due to a contradiction
            if (modifiers_has(modifiers, decl_modifiers::EXTERN)) {
                return make_syntax_err("Extern declarations may not be value-initialized",
                                       syntax::error::EXTERN_VALUE_INITIALIZED,
                                       start_token);
            }
        } else if (!modifiers_has(modifiers, decl_modifiers::EXTERN)) {
            return make_syntax_err(
                "Non-extern declarations must be value-initialized; use '= undefined' to leave a "
                "'let mut' unspecified",
                syntax::error::DECL_MISSING_VALUE,
                start_token);
        }
        return parser.expect_semicolon();
    }};
    if (auto parsed{parse_type_and_value()}; !parsed) {
        // A declaration that got as far as its name still declares it
        if (!statement_start || modifiers_has(modifiers, decl_modifiers::EXTERN)) {
            return stdx::err{std::move(parsed.error())};
        }
        parser.abandon_statement(*statement_start, std::move(parsed.error()));
        decl_value.emplace(parser.add_expr<error_expr>(parser.get_current_token()));
    }

    const auto decl{
        parser.add_node<stmt_handle, decl_stmt>(source_info<syntax::token_t>::get(span_start),
                                                start_token,
                                                decl_name,
                                                decl_type,
                                                decl_value,
                                                modifiers,
                                                extern_target,
                                                link_name,
                                                std::move(attributes))};
    if (decl_value && decl_value->is<function_expr>()) {
        auto& ast{parser.get_ast()};
        ast.get_as_mut<function_expr>(**decl_value).declaring_decl.emplace(*decl);

        // `__ghoti_f@default<k>` siblings for calls that leave `f`'s defaults off
        const auto wrappers{TRY(build_default_wrappers(parser,
                                                       function_handle{**decl_value},
                                                       decl_name_token,
                                                       ast.get_as<identifier_expr>(decl_name).name,
                                                       false))};

        // A `@[testing]` function's wrappers call it, so they're `@[testing]` as well
        const auto listed{[&](attribute_kind kind) {
            const auto of{[&](const stdx::option<attribute_list>& list) {
                return list ? list->find(kind) : stdx::none;
            }};
            return of(ast.get_as<decl_stmt>(*decl).attributes)
                .or_else([&] { return of(ast.get_as<function_expr>(**decl_value).attributes); })
                .transform([](const attribute& a) { return a; });
        }};
        const auto testing{listed(attribute_kind::TESTING)};

        // A default of `@src()` is the call's own place
        const auto is_src{[&](const function_expr::parameter& p) {
            const auto call{p.default_value ? ast.get_as_opt<call_expr>(*p.default_value)
                                            : stdx::none};
            return call && call->function.is<identifier_expr>() &&
                   call->function.get_builtin() == syntax::builtin_t::SRC;
        }};

        // A tracked function's wrappers pass its caller along
        const auto& params{ast.get_as<function_expr>(**decl_value).parameters};
        const bool  tracked{listed(attribute_kind::TRACK_CALLER).has_value() ||
                            std::ranges::any_of(params, is_src)};
        for (const auto& wrapper : wrappers) {
            attribute_list inherited;
            if (testing) { inherited.items.emplace_back(*testing); }
            if (tracked) {
                inherited.items.emplace_back(attribute{
                    .name = identifier_handle{ast.add_node(
                        decl_name_token, decl_name_token, identifier_expr{"track_caller"})},
                    .kind = attribute_kind::TRACK_CALLER,
                    .args = {},
                });
            }
            if (!inherited.items.empty()) {
                ast.get_as_mut<function_expr>(*wrapper.fn).attributes.emplace(std::move(inherited));
            }
            const auto wrapper_decl{parser.add_node<stmt_handle, decl_stmt>(
                decl_name_token,
                wrapper.name,
                stdx::none,
                stdx::option<expr_handle>{expr_handle{wrapper.fn}},
                decl_modifiers::COMPTIME | (modifiers & ACCESS_MODIFIERS),
                stdx::none,
                stdx::none,
                stdx::none)};
            ast.get_as_mut<decl_stmt>(*wrapper_decl).is_synthesized = true;
            ast.get_as_mut<function_expr>(*wrapper.fn).declaring_decl.emplace(*wrapper_decl);
            parser.queue_synthesized(wrapper_decl);
        }
    }
    return decl;
}

auto defer_stmt::parse(ast::parser& parser) -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    if (parser.peek_token_is(syntax::token_type_t::END) ||
        parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
        return make_syntax_err("Defer statements require an statement to defer",
                               syntax::error::DEFER_MISSING_DEFERREE,
                               start_token);
    }
    parser.advance();
    const auto stmt{TRY(parser.parse_statement())};

    // The statement has different restrictions from expression alternates
    if (!stmt.any<expr_stmt, discard_stmt, block_stmt>()) {
        return make_syntax_err("Deferred statements must be expressions, discards, or blocks",
                               syntax::error::ILLEGAL_DEFERRED_STATEMENT,
                               parser.get_span_of(*stmt));
    }
    return parser.add_stmt<defer_stmt>(start_token, stmt);
}

auto errdefer_stmt::parse(ast::parser& parser) -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    const auto capture{TRY(try_parse_capture(parser))};

    if (parser.peek_token_is(syntax::token_type_t::END) ||
        parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
        return make_syntax_err("Errdefer statements require a statement to defer",
                               syntax::error::DEFER_MISSING_DEFERREE,
                               start_token);
    }
    parser.advance();
    const auto stmt{TRY(parser.parse_statement())};

    if (!stmt.any<expr_stmt, discard_stmt, block_stmt>()) {
        return make_syntax_err("Deferred statements must be expressions, discards, or blocks",
                               syntax::error::ILLEGAL_DEFERRED_STATEMENT,
                               parser.get_span_of(*stmt));
    }
    const auto deferred{wrap_captured_body(parser, capture, stmt, false, true)};
    return parser.add_stmt<errdefer_stmt>(start_token, deferred, capture);
}

auto discard_stmt::parse(ast::parser& parser) -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    TRY(parser.expect_peek(syntax::token_type_t::ASSIGN));
    if (parser.peek_token_is(syntax::token_type_t::END) ||
        parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
        return make_syntax_err("Discarded statements must have a statement to discard",
                               syntax::error::DISCARD_MISSING_DISCARDEE,
                               parser.get_current_token());
    }

    parser.advance();
    const auto expr{TRY(parser.parse_expression())};

    TRY(parser.expect_semicolon());
    return parser.add_stmt<discard_stmt>(start_token, expr);
}

auto expr_stmt::parse(ast::parser& parser, syntax::semicolon_behavior behavior)
    -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    // A statement led by a block-like expression ends with it: `if (c) { ... }` then `*p = 1;`
    // are two statements, not a product assigned to
    using tt = syntax::token_type_t;
    constexpr std::array BLOCK_LIKE{
        tt::IF, tt::MATCH, tt::LOOP, tt::FOR, tt::WHILE, tt::DO, tt::UNROLL};
    const auto block_like{std::ranges::contains(BLOCK_LIKE, start_token.type)};
    const auto expr{TRY(parser.parse_expression(block_like ? syntax::bind_precedence::LABEL
                                                           : syntax::bind_precedence::LOWEST))};

    using behavior_t = syntax::semicolon_behavior;
    const auto has_semicolon{parser.current_token_is(syntax::token_type_t::SEMICOLON)};
    const auto at_block_end{parser.current_token_is(syntax::token_type_t::RBRACE)};

    const auto check_illegal_semicolon = [&] -> stdx::option<stdx::err<syntax::diagnostic>> {
        const auto semicolon{parser.advance()};
        if (behavior == behavior_t::DISALLOW) {
            return syntax::make_syntax_err("Semicolon is not allowed in this context",
                                           syntax::error::UNEXPECTED_TOKEN,
                                           semicolon);
        }
        return stdx::none;
    };

    auto terminated{false};

    // RBRACE would mean we're at the end of a block and a semicolon is never required
    if (at_block_end) {
        if (parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
            if (auto err{check_illegal_semicolon()}) { return std::move(*err); }
            terminated = true;
        }
    } else if (has_semicolon) {
        terminated = true;
    } else {
        if (parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
            if (auto err{check_illegal_semicolon()}) { return std::move(*err); }
            terminated = true;
        } else if (behavior == behavior_t::REQUIRE) {
            TRY(parser.expect_peek(syntax::token_type_t::SEMICOLON));
            terminated = true;
        }
    }
    return parser.add_stmt<expr_stmt>(start_token, expr, terminated);
}

namespace {

[[nodiscard]] auto parse_import_payload(ast::parser& parser)
    -> stdx::result<import_payload_handle, syntax::diagnostic> {
    if (parser.peek_token_is(syntax::token_type_t::IDENT)) {
        TRY(parser.expect_peek(syntax::token_type_t::IDENT));
        return TRY(identifier_expr::parse(parser));
    }

    if (parser.peek_token_is(syntax::token_type_t::STRING)) {
        TRY(parser.expect_peek(syntax::token_type_t::STRING));
        const string_handle string{TRY(string_expr::parse(parser))};

        if (parser.get_node<string_expr>(*string).value.empty()) {
            return make_syntax_err("File import names cannot be empty",
                                   syntax::error::EMPTY_FILE_IMPORT,
                                   parser.get_span_of(*string));
        }
        return string;
    }

    return make_syntax_err("Imported payloads may only be filename strings or module identifiers",
                           syntax::error::ILLEGAL_IMPORT_TYPE,
                           parser.get_peek_token());
}

} // namespace

auto import_stmt::parse(ast::parser&                  parser,
                        stdx::option<attribute_list>  attributes,
                        stdx::option<source_location> span_start)
    -> stdx::result<stmt_handle, syntax::diagnostic> {
    // A start token of public is guaranteed to be followed by an import
    PROFILE_FINE_FUNCTION();
    auto start_token{parser.get_current_token()};
    if (parser.current_token_is(syntax::token_type_t::PUBLIC)) {
        start_token.type = mark_of(TRY(parser.parse_access()));
        parser.advance();
    }

    // `c` before a file's name marks it a C header, where `import c;` is a module named `c`
    const bool is_c_header{[&] {
        if (!parser.peek_token_is(syntax::token_type_t::IDENT) ||
            parser.get_peek_token().slice != "c") {
            return false;
        }
        ast::parser::transaction marker{parser};
        parser.advance();
        if (!parser.peek_token_is(syntax::token_type_t::STRING)) { return false; }
        marker.commit();
        return true;
    }()};
    auto       imported_core{TRY(parse_import_payload(parser))};

    stdx::option<discardable_ident_handle> imported_alias;
    stdx::option<match_pattern_handle>     taken;
    if (parser.peek_token_is(syntax::token_type_t::AS)) {
        parser.advance();
        if (starts_destructure_pattern(parser)) {
            taken = TRY(parse_taken_names(parser));
            // Only what reads the source sees that the module was given no name
            if (parser.synthesizes_default_wrappers()) {
                imported_alias.emplace(discardable_ident_handle{*parser.add_written_identifier(
                    parser.get_location_of(**taken), parser.next_hidden_name())});
            }
        } else if (parser.peek_token_is(syntax::token_type_t::UNDERSCORE)) {
            parser.advance();
            imported_alias.emplace(parser.add_node<discardable_ident_handle, ast::discarded>(
                parser.get_current_token()));
        } else {
            TRY(parser.expect_peek(syntax::token_type_t::IDENT));
            imported_alias.emplace(discardable_ident_handle{TRY(identifier_expr::parse(parser))});
        }
    } else if (imported_core->get_kind() == node_kind::STRING_EXPRESSION &&
               (is_c_header || !parser.in_test_block())) {
        return make_syntax_err("All file imports must be aliased to an identifier",
                               syntax::error::FILE_IMPORT_MISSING_ALIAS,
                               start_token);
    }

    for (const auto& item : attributes ? attributes->items : std::vector<attribute>{}) {
        const auto& spec{attribute_spec_of(item.kind)};
        if (!static_cast<bool>(spec.targets & attribute_target::IMPORT)) {
            return make_syntax_err(
                fmt::format("Attribute '{}' can't be applied to an import", spec.name),
                syntax::error::MISPLACED_ATTRIBUTES,
                start_token);
        }
        if (item.kind != attribute_kind::LINK) { continue; }
        if (!is_c_header) {
            return make_syntax_err("Attribute 'link' names the library a C header's declarations "
                                   "are linked from, so it goes on an 'import c'",
                                   syntax::error::MISPLACED_ATTRIBUTES,
                                   start_token);
        }
        const auto name{parser.get_ast().get_as_opt<string_expr>(item.args.front())};
        if (!name || name->value.empty()) {
            return make_syntax_err("Attribute 'link' takes the library's name as a string",
                                   syntax::error::ATTRIBUTE_ARITY,
                                   start_token);
        }
    }

    TRY(parser.expect_semicolon());
    // An attributed import starts at its `@[`, so a list on a line of its own stays with it
    const auto import{parser.add_node<stmt_handle, import_stmt>(
        span_start.value_or(source_info<syntax::token_t>::get(start_token)),
        start_token,
        imported_core,
        imported_alias,
        is_c_header,
        attributes,
        taken)};
    if (taken && imported_alias) {
        const auto access{import_stmt::access(ast::node_id{import})};
        declare_taken_names(parser,
                            start_token,
                            *taken,
                            identifier_handle{**imported_alias},
                            access == access_level::EVERYWHERE ? decl_modifiers::PUBLIC
                            : access == access_level::PACKAGE  ? decl_modifiers::PUBLIC_PACKAGE
                            : access == access_level::MODULE   ? decl_modifiers::PUBLIC_MODULE
                                                               : decl_modifiers{},
                            attributes);
    }
    return import;
}

auto import_stmt::library(const AST& tree) const noexcept -> std::string_view {
    const auto named{attribute_arg(attributes, attribute_kind::LINK)};
    const auto name{named ? tree.get_as_opt<string_expr>(*named) : stdx::none};
    return name ? name->value : std::string_view{};
}

auto import_stmt::get_name(const AST& tree) const noexcept
    -> stdx::option<std::pair<ast::identifier_handle, std::string_view>> {
    if (taken) { return stdx::none; }
    return get_binding(tree);
}

auto import_stmt::get_binding(const AST& tree) const noexcept
    -> stdx::option<std::pair<ast::identifier_handle, std::string_view>> {
    if (alias) {
        return tree.get_as_opt<ast::identifier_expr>(*alias).transform(
            [&](auto ident) { return std::pair{ast::identifier_handle{*alias}, ident.name}; });
    }

    return tree.get_as_opt<ast::identifier_expr>(payload).transform(
        [this](auto ident) { return std::pair{payload, ident.name}; });
}

auto return_stmt::parse(ast::parser& parser, syntax::semicolon_behavior behavior)
    -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    stdx::option<expr_handle> value;
    if (!parser.peek_token_is(syntax::token_type_t::END) &&
        !parser.peek_token_is(syntax::token_type_t::SEMICOLON) &&
        (behavior != syntax::semicolon_behavior::DISALLOW ||
         (!parser.peek_token_is(syntax::token_type_t::COMMA) &&
          !parser.peek_token_is(syntax::token_type_t::RBRACE)))) {
        parser.advance();
        value.emplace(TRY(parser.parse_expression()));
    }

    if (behavior == syntax::semicolon_behavior::REQUIRE) {
        TRY(parser.expect_semicolon());
    } else if (behavior == syntax::semicolon_behavior::ALLOWED &&
               parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
        parser.advance();
    }
    return parser.add_stmt<return_stmt>(start_token, value);
}

auto yield_stmt::parse(ast::parser& parser, syntax::semicolon_behavior behavior)
    -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    parser.advance();
    const auto value{TRY(parser.parse_expression())};
    if (behavior == syntax::semicolon_behavior::REQUIRE) {
        TRY(parser.expect_semicolon());
    } else if (behavior == syntax::semicolon_behavior::ALLOWED &&
               parser.peek_token_is(syntax::token_type_t::SEMICOLON)) {
        parser.advance();
    }
    return parser.add_stmt<yield_stmt>(start_token, value);
}

auto test_stmt::parse(ast::parser& parser) -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};

    // The identifier under test, spelled as a name and its members
    stdx::option<expr_handle> subject;
    if (parser.peek_token_is(syntax::token_type_t::IDENT)) {
        parser.advance();
        expr_handle path{TRY(identifier_expr::parse(parser))};
        while (parser.peek_token_is(syntax::token_type_t::DOT)) {
            parser.advance(); // current == .
            path = TRY(dot_expr::parse(parser, path));
        }
        subject.emplace(path);
    }

    stdx::option<string_handle> description;
    if (parser.peek_token_is(syntax::token_type_t::STRING)) {
        parser.advance();
        description.emplace(TRY(string_expr::parse(parser)));

        // Empty strings aren't supported since one should just use no description
        if (parser.get_node<string_expr>(**description).value.empty()) {
            return make_syntax_err("Test descriptions may not be empty when present",
                                   syntax::error::EMPTY_TEST_DESCRIPTION,
                                   parser.get_span_of(**description));
        }
    }

    TRY(parser.expect_peek(syntax::token_type_t::LBRACE));
    const auto         test_block_guard{parser.enter_test_block()};
    const block_handle block{TRY(block_stmt::parse(parser))};
    return parser.add_stmt<test_stmt>(start_token, subject, description, block);
}

namespace {

// Parses an optional `(P: type, comptime n: usize, ...)` parameter list after `impl`.
[[nodiscard]] auto parse_impl_params(ast::parser& parser, bool& force_break)
    -> stdx::result<std::vector<function_expr::parameter>, syntax::diagnostic> {
    using tt = syntax::token_type_t;
    std::vector<function_expr::parameter> params;
    if (!parser.peek_token_is(tt::LPAREN)) { return params; }

    parser.advance(); // current == (
    while (!parser.peek_token_is(tt::RPAREN) && !parser.peek_token_is(tt::END)) {
        parser.advance(); // current == first token of the parameter

        bool is_comptime{false};
        if (parser.current_token_is(tt::COMPTIME)) {
            is_comptime = true;
            parser.advance();
        }

        const identifier_handle name{TRY(identifier_expr::parse(parser))};
        const auto [param_type, initialized]{TRY(explicit_type::parse_opt_init(parser))};
        if (initialized || !param_type) {
            return make_syntax_err("`impl` parameters must be explicitly typed and may not have "
                                   "default values",
                                   syntax::error::ILLEGAL_EXPLICIT_TYPE,
                                   parser.get_current_token());
        }

        // `impl(Ts: type...)`: the last parameter may be a pack, bound by the target's spread
        bool is_pack{false};
        if (parser.peek_token_is(tt::ELLIPSIS)) {
            parser.advance();
            is_pack = true;
        }
        params.emplace_back(name, *param_type, is_comptime, is_pack, is_comptime);
        if (!parser.peek_token_is(tt::RPAREN)) {
            TRY(parser.expect_peek(tt::COMMA));
            force_break = parser.peek_token_is(tt::RPAREN); // trailing comma before `)`
            if (is_pack && !force_break) {
                return make_syntax_err("A parameter pack must be the last parameter",
                                       syntax::error::PACK_PARAM_NOT_LAST,
                                       parser.get_current_token());
            }
        }
    }
    TRY(parser.expect_peek(tt::RPAREN));
    return params;
}

} // namespace

auto impl_stmt::parse(ast::parser&                  parser,
                      stdx::option<attribute_list>  attributes,
                      stdx::option<source_location> span_start)
    -> stdx::result<stmt_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    using tt = syntax::token_type_t;
    const auto start_token{parser.get_current_token()};
    for (const auto& item : attributes ? attributes->items : std::vector<attribute>{}) {
        const auto& spec{attribute_spec_of(item.kind)};
        if (!static_cast<bool>(spec.targets & attribute_target::IMPL)) {
            return make_syntax_err(
                fmt::format("Attribute '{}' can't be applied to an impl", spec.name),
                syntax::error::MISPLACED_ATTRIBUTES,
                start_token);
        }
    }

    auto region_params{TRY(try_parse_region_params(parser))};
    bool impl_params_force_break{false};
    auto impl_params{TRY(parse_impl_params(parser, impl_params_force_break))};

    // `impl !I for T {}` promises that `T` never implements `I`
    const bool negative{parser.peek_token_is(tt::BANG)};
    if (negative) { parser.advance(); }
    const auto negation{parser.get_current_token()};

    const auto first_type{TRY(explicit_type::parse(parser))};

    stdx::option<explicit_type_id> interface_type;
    explicit_type_id               target_type{first_type};
    if (parser.peek_token_is(tt::FOR)) {
        parser.advance(); // current == for
        interface_type.emplace(first_type);
        target_type = TRY(explicit_type::parse(parser));
    }

    if (negative && !interface_type) {
        return make_syntax_err("A negative impl names the interface its target never "
                               "implements: `impl !I for T {}`",
                               syntax::error::NEGATIVE_IMPL_MISSING_INTERFACE,
                               negation);
    }

    std::vector<where_item> where_clause;
    if (parser.peek_token_is(tt::WHERE)) { where_clause = TRY(parse_where_clause(parser)); }

    if (!parser.peek_token_is(tt::LBRACE)) {
        return make_syntax_err("`impl` blocks require a `{ ... }` body",
                               syntax::error::IMPL_MISSING_TARGET,
                               parser.get_peek_token());
    }
    std::vector<cfg_item_group<member_handle>> cfg_groups;

    auto        members{TRY(parse_member_block(parser, cfg_groups))};
    member_list written{members};
    for (const auto& group : cfg_groups) {
        for (const auto& arm : group.arms) {
            written.insert(written.end(), arm.items.begin(), arm.items.end());
        }
    }
    if (negative && !written.empty()) {
        return make_syntax_err("A negative impl implements nothing, so its body is empty",
                               syntax::error::NEGATIVE_IMPL_HAS_MEMBERS,
                               parser.get_span_of(*written.front()));
    }

    // An interface's defaults are the only ones its methods take, through `dyn` or not, so an
    // implementation inherits them instead of writing its own
    if (interface_type) {
        const auto& ast{parser.get_ast()};
        for (const auto member : written) {
            const auto decl{ast.get_as_opt<decl_stmt>(*member)};
            const auto fn{decl && decl->value ? ast.get_as_opt<function_expr>(**decl->value)
                                              : stdx::none};
            if (!fn) { continue; }
            for (const auto& param : fn->parameters) {
                if (!param.default_value) { continue; }
                return make_syntax_err("An implementation of an interface can't give a parameter "
                                       "a default value; calls use the interface's defaults",
                                       syntax::error::FN_PARAMETER_HAS_DEFAULT_VALUE,
                                       parser.get_span_of(**param.default_value));
            }
        }
    }

    return parser.add_node<stmt_handle, impl_stmt>(
        span_start.value_or(source_info<syntax::token_t>::get(start_token)),
        start_token,
        std::move(impl_params),
        interface_type,
        target_type,
        std::move(members),
        impl_params_force_break,
        negative,
        std::move(where_clause),
        std::move(attributes),
        std::move(cfg_groups),
        std::move(region_params));
}

auto gating_attributes(const AST& ast, node_id id) noexcept -> const stdx::option<attribute_list>& {
    static const stdx::option<attribute_list> NONE;
    if (const auto decl{ast.get_as_opt<decl_stmt>(id)}) { return decl->attributes; }
    if (const auto import{ast.get_as_opt<import_stmt>(id)}) { return import->attributes; }
    if (const auto impl{ast.get_as_opt<impl_stmt>(id)}) { return impl->attributes; }
    if (const auto check{ast.get_as_opt<discard_stmt>(id)}) { return check->attributes; }
    return NONE;
}

auto is_test_only(const AST& ast, node_id id) noexcept -> bool {
    const auto marked{[](const stdx::option<attribute_list>& list) {
        return list && list->find(attribute_kind::TESTING).has_value();
    }};
    if (marked(gating_attributes(ast, id))) { return true; }
    const auto decl{ast.get_as_opt<decl_stmt>(id)};
    if (!decl || !decl->value) { return false; }
    const auto literal{ast.get_as_opt<function_expr>(**decl->value)};
    return literal && marked(literal->attributes);
}

} // namespace ghoti::ast
