#include "compiler/syntax/operators.hh"

#include <algorithm>
#include <string_view>

#include <stdx/fixed/enum_map.hh>
#include <stdx/fixed/hash_table.hh>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/syntax/token_type.hh"
#include "support/string_utils.hh"

namespace ghoti::syntax {

namespace {

constexpr auto ALL_OPERATORS{
    string_utils::make_constexpr_map<token_type_t>(operators::ASSIGN,
                                                   operators::PLUS,
                                                   operators::PLUS_PLUS,
                                                   operators::PIPE_PIPE,
                                                   operators::PLUS_ASSIGN,
                                                   operators::PLUS_PERCENT,
                                                   operators::PLUS_PERCENT_ASSIGN,
                                                   operators::PLUS_PIPE,
                                                   operators::PLUS_PIPE_ASSIGN,
                                                   operators::MINUS,
                                                   operators::MINUS_MINUS,
                                                   operators::MINUS_ASSIGN,
                                                   operators::MINUS_PERCENT,
                                                   operators::MINUS_PERCENT_ASSIGN,
                                                   operators::MINUS_PIPE,
                                                   operators::MINUS_PIPE_ASSIGN,
                                                   operators::STAR,
                                                   operators::STAR_ASSIGN,
                                                   operators::STAR_PERCENT,
                                                   operators::STAR_PERCENT_ASSIGN,
                                                   operators::STAR_PIPE,
                                                   operators::STAR_PIPE_ASSIGN,
                                                   operators::SLASH,
                                                   operators::SLASH_ASSIGN,
                                                   operators::PERCENT,
                                                   operators::PERCENT_ASSIGN,
                                                   operators::BANG,
                                                   operators::QUESTION,
                                                   operators::AND_MUT,
                                                   operators::CARET_MUT,
                                                   operators::AND_MUT_POLY,
                                                   operators::CARET_MUT_POLY,
                                                   operators::BW_AND,
                                                   operators::BW_AND_ASSIGN,
                                                   operators::BW_OR,
                                                   operators::BW_OR_ASSIGN,
                                                   operators::SHL,
                                                   operators::SHL_ASSIGN,
                                                   operators::SHL_PERCENT,
                                                   operators::SHL_PERCENT_ASSIGN,
                                                   operators::SHL_PIPE,
                                                   operators::SHL_PIPE_ASSIGN,
                                                   operators::SHR,
                                                   operators::SHR_ASSIGN,
                                                   operators::NOT,
                                                   operators::NOT_ASSIGN,
                                                   operators::CARET,
                                                   operators::XOR_ASSIGN,
                                                   operators::BOOLEAN_AND,
                                                   operators::BOOLEAN_OR,
                                                   operators::LT,
                                                   operators::LT_EQ,
                                                   operators::GT,
                                                   operators::GT_EQ,
                                                   operators::EQ,
                                                   operators::NEQ,
                                                   operators::ELLIPSIS,
                                                   operators::DOT,
                                                   operators::DOT_DOT,
                                                   operators::DOT_DOT_EQ,
                                                   operators::FAT_ARROW,
                                                   operators::COMMENT,
                                                   operators::MULTILINE_STRING,
                                                   operators::NULL_TERMINATED)};

constexpr auto ALL_OPERATORS_TT{[] -> auto {
    stdx::fixed::enum_map<token_type_t, stdx::option<std::string_view>> operators;
    for (const auto& [name, tok] : ALL_OPERATORS) { operators[tok] = name; }
    return operators;
}()};

// The lexer asks for this on every operator it reads, so it is computed once
constexpr auto MAX_OPERATOR_LENGTH{
    std::ranges::max_element(ALL_OPERATORS, [](auto a, auto b) -> bool {
        return a.first.size() < b.first.size();
    })->first.size()};

} // namespace

auto max_operator_length() noexcept -> usize { return MAX_OPERATOR_LENGTH; }

auto get_operator_opt(std::string_view sv) noexcept -> stdx::option<token_type_t> {
    return ALL_OPERATORS.get_opt(sv).materialize();
}

auto get_operator_opt(token_type_t tt) noexcept -> stdx::option<std::string_view> {
    return ALL_OPERATORS_TT[tt];
}

} // namespace ghoti::syntax
