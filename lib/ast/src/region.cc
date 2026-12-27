#include "ast/region.hh"

#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/result.hh>

#include "ast/parser.hh"
#include "syntax/error.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::ast {

namespace {

using tt = syntax::token_type_t;

[[nodiscard]] auto expected_region(const syntax::token_t& found) -> stdx::err<syntax::diagnostic> {
    return syntax::make_syntax_err(
        fmt::format("Only regions such as `'r` go between `<` and `>`, found {}; a type is taken "
                    "as a parameter: `fn(comptime T: type)`",
                    syntax::token_type::describe(found.type)),
        syntax::error::EXPECTED_REGION,
        found);
}

} // namespace

auto parse_region(ast::parser& parser) -> stdx::result<region_name, syntax::diagnostic> {
    if (!parser.peek_token_is(tt::REGION)) { return expected_region(parser.get_peek_token()); }
    parser.advance();
    const auto& token{parser.get_current_token()};
    return region_name{.name = token.slice.substr(1), .at = {token.line, token.column}};
}

auto try_parse_region_params(ast::parser& parser)
    -> stdx::result<std::vector<region_param>, syntax::diagnostic> {
    std::vector<region_param> params;
    if (!parser.peek_token_is(tt::LT)) { return params; }
    const auto open{parser.get_peek_token()};
    parser.advance(); // current == <
    if (parser.peek_token_is(tt::GT)) {
        return syntax::make_syntax_err("A region list names at least one region; drop the `<>`",
                                       syntax::error::EMPTY_REGION_LIST,
                                       open);
    }

    while (true) {
        region_param param{.region = TRY(parse_region(parser))};
        if (parser.peek_token_is(tt::COLON)) {
            parser.advance(); // current == :
            param.bounds.emplace_back(TRY(parse_region(parser)));
            while (parser.peek_token_is(tt::PLUS)) {
                parser.advance(); // current == +
                param.bounds.emplace_back(TRY(parse_region(parser)));
            }
        }
        params.emplace_back(std::move(param));
        if (!parser.peek_token_is(tt::COMMA)) { break; }
        parser.advance(); // current == ,
    }
    TRY(parser.expect_closing_angle());
    return params;
}

auto region_args_ahead(ast::parser& parser) -> bool {
    if (!parser.peek_token_is(tt::LT)) { return false; }
    const ast::parser::transaction tx{parser};
    parser.advance();
    return parser.peek_token_is(tt::REGION);
}

auto parse_region_args(ast::parser& parser)
    -> stdx::result<std::vector<region_name>, syntax::diagnostic> {
    parser.advance(); // current == <
    std::vector<region_name> args;
    args.emplace_back(TRY(parse_region(parser)));
    while (parser.peek_token_is(tt::COMMA)) {
        parser.advance(); // current == ,
        args.emplace_back(TRY(parse_region(parser)));
    }
    TRY(parser.expect_closing_angle());
    return args;
}

} // namespace ghoti::ast
