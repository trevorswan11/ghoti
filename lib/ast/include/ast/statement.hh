#pragma once

#include <string_view>
#include <utility>
#include <vector>

#include <magic_enum/magic_enum.hpp>
#include <stdx/enum.hh>
#include <stdx/iterator.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ast/access_level.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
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

struct block_stmt {
    MAKE_ITERATOR(statements_t, std::vector<stmt_handle>, statements);

    statements_t statements;
    bool         is_comptime{false};

    [[nodiscard]] static auto parse(ast::parser& parser, bool is_comptime = false)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

struct break_stmt {
    stdx::option<identifier_handle> label;
    stdx::option<expr_handle>       expression;

    [[nodiscard]] static auto
    parse(ast::parser&               parser,
          syntax::semicolon_behavior behavior = syntax::semicolon_behavior::REQUIRE)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

struct cfg_stmt {
    struct arm {
        stdx::option<expr_handle>     predicate;
        std::vector<stmt_handle>      items;
        stdx::option<source_location> close; // the `}` of a braced body, for its comments
    };

    std::vector<arm> arms;
    // `@cfg(predicate);` first in a file, whose one arm holds everything after it
    bool whole_file{false};

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

struct continue_stmt {
    stdx::option<identifier_handle> label;

    [[nodiscard]] static auto
    parse(ast::parser&               parser,
          syntax::semicolon_behavior behavior = syntax::semicolon_behavior::REQUIRE)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

enum class decl_modifiers : u16 {
    MUT         = 1 << 0, // `let mut`, or `comptime let mut` with `COMPTIME`
    LET         = 1 << 1,
    COMPTIME    = 1 << 2, // `const`, or `comptime let mut` with `MUT`
    PUBLIC      = 1 << 3,
    EXTERN      = 1 << 4,
    EXPORT      = 1 << 5,
    THREADLOCAL = 1 << 6,
    WEAK        = 1 << 7,
    // `pub(mod)` and `pub(package)`, each in place of `PUBLIC`
    PUBLIC_MODULE  = 1 << 8,
    PUBLIC_PACKAGE = 1 << 9,
};

MAKE_ENUM_OPERATORS(decl_modifiers)

// The modifiers that say how far a declaration reaches, of which it has at most one
inline constexpr decl_modifiers ACCESS_MODIFIERS{
    decl_modifiers::PUBLIC | decl_modifiers::PUBLIC_MODULE | decl_modifiers::PUBLIC_PACKAGE};

struct decl_stmt {
    // `let pattern = v else |e| { ... }` as written, for passes that only read the source
    struct destructure_source {
        match_pattern_handle      pattern;
        stdx::option<stmt_handle> otherwise;
        stdx::option<capture_t>   else_capture;
    };

    identifier_handle              name;
    stdx::option<explicit_type_id> explicit_type;
    stdx::option<expr_handle>      value;
    decl_modifiers                 modifiers;
    stdx::option<string_handle>    extern_target;
    stdx::option<string_handle>    link_name;
    stdx::option<attribute_list>   attributes;
    // Written by the parser rather than the user: `__ghoti_f@default<k>` for a call leaving `f`'s
    // defaults off, or the value a destructuring takes apart
    bool is_synthesized{false};

    stdx::option<destructure_source> destructure{};

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<stmt_handle, syntax::diagnostic>;

    [[nodiscard]] auto access() const noexcept -> access_level {
        if (has_modifier(decl_modifiers::PUBLIC)) { return access_level::EVERYWHERE; }
        if (has_modifier(decl_modifiers::PUBLIC_PACKAGE)) { return access_level::PACKAGE; }
        if (has_modifier(decl_modifiers::PUBLIC_MODULE)) { return access_level::MODULE; }
        return access_level::FILE;
    }
    [[nodiscard]] auto has_modifier(decl_modifiers flag) const noexcept -> bool {
        return modifiers_has(modifiers, flag);
    }

  private:
    static auto modifiers_has(decl_modifiers modifiers, decl_modifiers flag) noexcept -> bool {
        return static_cast<bool>(modifiers & flag);
    }
};

struct defer_stmt {
    stmt_handle deferred;

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

struct errdefer_stmt {
    stmt_handle             deferred;
    stdx::option<capture_t> capture;

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

struct discard_stmt {
    expr_handle discarded;
    // Those of the import whose names it checks, which say when it is there at all
    stdx::option<attribute_list> attributes{};

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

struct expr_stmt {
    expr_handle expression;
    bool        terminated;

    [[nodiscard]] static auto parse(ast::parser& parser, syntax::semicolon_behavior behavior)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

// `let .{ .x = |x| } = v;`, with the current token on the last modifier
// The `.{ .|A| }` of `import X as .{ .|A| }`, whose first token comes next
[[nodiscard]] auto parse_taken_names(ast::parser& parser)
    -> stdx::result<match_pattern_handle, syntax::diagnostic>;
// Declares each name `taken` binds as that of the module `imported` is bound to
auto               declare_taken_names(ast::parser&                        parser,
                                       const syntax::token_t&              start,
                                       match_pattern_handle                taken,
                                       identifier_handle                   imported,
                                       decl_modifiers                      access,
                                       const stdx::option<attribute_list>& attributes) -> void;
[[nodiscard]] auto parse_destructure(ast::parser&           parser,
                                     const syntax::token_t& start_token,
                                     source_location        span_start,
                                     decl_modifiers         modifiers)
    -> stdx::result<stmt_handle, syntax::diagnostic>;

class AST;

struct import_stmt {
    import_payload_handle                  payload;
    stdx::option<discardable_ident_handle> alias;
    // `import c "header.h" as name;`: the file is a C header, to be read through translate-c
    bool                         is_c_header{false};
    stdx::option<attribute_list> attributes{};
    // `import X as .{ .|A| }`: the names taken out of it, as written. The module itself has none
    stdx::option<match_pattern_handle> taken{};

    [[nodiscard]] static constexpr auto access(ast::node_id id) noexcept -> access_level {
        return access_of(id.get_token_type());
    }

    // `attributes` is the list already read ahead of the statement, starting at `span_start`
    [[nodiscard]] static auto parse(ast::parser&                  parser,
                                    stdx::option<attribute_list>  attributes = stdx::none,
                                    stdx::option<source_location> span_start = stdx::none)
        -> stdx::result<stmt_handle, syntax::diagnostic>;

    // The library `@[link("name")]` says a C header's declarations are linked from, else empty
    [[nodiscard]] auto library(const AST& tree) const noexcept -> std::string_view;

    // The name the program gave the module, none where it only took names out of it
    [[nodiscard]] auto get_name(const AST& tree) const noexcept
        -> stdx::option<std::pair<ast::identifier_handle, std::string_view>>;
    // The name the module is bound to, which no source can spell where it was given none
    [[nodiscard]] auto get_binding(const AST& tree) const noexcept
        -> stdx::option<std::pair<ast::identifier_handle, std::string_view>>;
};

struct return_stmt {
    stdx::option<expr_handle> expression;

    [[nodiscard]] static auto
    parse(ast::parser&               parser,
          syntax::semicolon_behavior behavior = syntax::semicolon_behavior::REQUIRE)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

// `yield x;`, handing `x` to a `gen fn`'s caller
struct yield_stmt {
    expr_handle value;

    [[nodiscard]] static auto
    parse(ast::parser&               parser,
          syntax::semicolon_behavior behavior = syntax::semicolon_behavior::REQUIRE)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

struct test_stmt {
    // `test Allocator.free`: the identifier under test, a name or a chain of `.member`s
    stdx::option<expr_handle>   subject;
    stdx::option<string_handle> description;
    block_handle                block;

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

struct impl_stmt {
    std::vector<function_expr::parameter> impl_params;
    stdx::option<explicit_type_id>        interface_type;
    explicit_type_id                      target_type;
    member_list                           members;
    bool impl_params_force_break{false}; // trailing comma before `)`
    bool negative{false};                // `impl !I for T {}`: the target never implements `I`
    // `where T: A + B, (cond)`, which limits the instantiations the impl applies to
    std::vector<where_item> where_clause{};
    // `@[testing]` or `@[cfg(...)]`, which keep or drop the whole impl
    stdx::option<attribute_list>               attributes{};
    std::vector<cfg_item_group<member_handle>> member_cfg_groups{};
    // `impl<'r>(T: type)`
    std::vector<region_param> region_params{};

    // `attributes` is the list already read ahead of the statement, starting at `span_start`
    [[nodiscard]] static auto parse(ast::parser&                  parser,
                                    stdx::option<attribute_list>  attributes = stdx::none,
                                    stdx::option<source_location> span_start = stdx::none)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
};

// The `@[...]` list of a declaration, an import or an impl, which may keep or drop it whole
[[nodiscard]] auto gating_attributes(const AST& ast, node_id id) noexcept
    -> const stdx::option<attribute_list>&;

// Whether `id` is compiled only in test builds
[[nodiscard]] auto is_test_only(const AST& ast, node_id id) noexcept -> bool;

} // namespace ast

} // namespace ghoti

template <> struct magic_enum::customize::enum_range<ghoti::ast::decl_modifiers> {
    static constexpr bool is_flags{true};
};
