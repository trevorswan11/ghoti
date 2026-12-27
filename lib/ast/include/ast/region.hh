#pragma once

#include <string_view>
#include <vector>

#include <stdx/result.hh>

#include "support/diagnostic.hh"
#include "syntax/error.hh"

namespace ghoti::ast {

class parser;

// `'r`, where a borrow's memory lives
struct region_name {
    std::string_view name; // without its `'`
    source_location  at;   // of the `'`

    [[nodiscard]] auto span() const noexcept -> source_span {
        return {at, {at.line, at.column + name.size() + 1}};
    }
    [[nodiscard]] auto is_static() const noexcept -> bool { return name == "static"; }
    [[nodiscard]] auto is_self() const noexcept -> bool { return name == "self"; }
};

// `'b: 'a + 'c` in a list, where `'b` outlives each of its bounds
struct region_param {
    region_name              region;
    std::vector<region_name> bounds{};
};

// The region at the peek token
[[nodiscard]] auto parse_region(parser& parser) -> stdx::result<region_name, syntax::diagnostic>;

// `<'a, 'b: 'a>` after a keyword, empty when no `<` follows
[[nodiscard]] auto try_parse_region_params(parser& parser)
    -> stdx::result<std::vector<region_param>, syntax::diagnostic>;

// Whether `<'a` comes next, which only a type's regions start
[[nodiscard]] auto region_args_ahead(parser& parser) -> bool;
[[nodiscard]] auto parse_region_args(parser& parser)
    -> stdx::result<std::vector<region_name>, syntax::diagnostic>;

} // namespace ghoti::ast
