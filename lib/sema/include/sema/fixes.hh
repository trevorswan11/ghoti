#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>

#include "ast/access_level.hh"
#include "ast/ast.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema {

// The edit adding `entry` after a closure literal's last capture, or giving it a clause of its own
[[nodiscard]] auto add_capture_edit(const ast::AST&           tree,
                                    const ast::function_expr& fn,
                                    std::string_view          entry) -> fix_edit;

// The edit turning a `&n` or `&mut n` capture into the copy `entry`
[[nodiscard]] auto copy_capture_edit(const ast::AST&             tree,
                                     const ast::closure_capture& capture,
                                     std::string_view            entry) -> fix_edit;

// The candidate nearest `name`, when one is close enough to be what was meant
[[nodiscard]] auto closest_name(std::string_view name, gsl::span<const std::string_view> candidates)
    -> stdx::option<std::string_view>;

// What a misspelled name gets when a candidate is close: a note asking, and the fix writing it
struct spelling_help {
    stdx::option<diagnostic_note> note{};
    std::vector<diagnostic_fix>   fixes{};
};
[[nodiscard]] auto spelling_help_for(std::string_view                  name,
                                     source_span                       written,
                                     gsl::span<const std::string_view> candidates) -> spelling_help;

// Where `node` writes the name it is an error about: a member access's member, or all of it
[[nodiscard]] auto name_span_of(const ast::AST& tree, ast::node_id node) -> source_span;

// Every name a bare identifier written at `at` in `m` could have been
[[nodiscard]] auto names_visible_at(const mod::module_t& m, source_location at)
    -> std::vector<std::string_view>;

// The fix making the `let` that declares `name`, as seen from `at`, a `let mut`
[[nodiscard]] auto mutable_fix(const mod::module_t& m, std::string_view name, source_location at)
    -> stdx::option<diagnostic_fix>;

// The edit adding `statement` after `m`'s last import, or on its first line
[[nodiscard]] auto import_edit(const mod::module_t& m, std::string_view statement) -> fix_edit;

// The edit writing `lines` as the last ones inside the braces `node` ends with
[[nodiscard]] auto append_lines_edit(const mod::module_t&         m,
                                     ast::node_id                 node,
                                     gsl::span<const std::string> lines) -> stdx::option<fix_edit>;

// The fix adding an arm for each of `missing` to the `match` written at `node`
[[nodiscard]] auto
missing_arms_fix(const mod::module_t& m, ast::node_id node, gsl::span<const std::string> missing)
    -> stdx::option<diagnostic_fix>;

// The fix writing `method` into the `impl` block at `block` from an interface of `declared`
[[nodiscard]] auto impl_stub_fix(const mod::module_t& m,
                                 ast::node_id         block,
                                 const mod::module_t& declared,
                                 std::string_view     method) -> stdx::option<diagnostic_fix>;

// Writes the `pub` of `level` before the declaration of `name`, over a narrower one there
[[nodiscard]] auto public_fix(const mod::module_t& owner,
                              ast::node_id         name,
                              std::string_view     spelled,
                              ast::access_level    level) -> stdx::option<diagnostic_fix>;

// The fix deriving `spelled` for the declaration `decl` of `owner` added to its `@[derive(...)]`s
[[nodiscard]] auto derive_fix(const mod::module_t& owner,
                              ast::node_id         decl,
                              std::string_view     spelled) -> stdx::option<diagnostic_fix>;

// The fix adding `needed` to the `where` item of `m` written over `bound`
[[nodiscard]] auto bound_fix(const mod::module_t& m, source_span bound, std::string_view needed)
    -> stdx::option<diagnostic_fix>;

// The fix moving a `where` item into the list declaring `param`, none for one on its own line
[[nodiscard]] auto region_bound_fix(const mod::module_t&                m,
                                    const std::vector<ast::where_item>& items,
                                    const ast::where_item&              item,
                                    const ast::region_param& param) -> stdx::option<diagnostic_fix>;

// Where a type or a `self` may name the region it borrows from
struct region_site {
    enum class kind : u8 {
        BORROW, // a `&T`, or a `&self`
        SLICE,
        NAMED,  // a type's own name, `Words` in `Words(T)`
        OBJECT, // a `dyn I` or a `dyn Fn(...)`, any `&` before it included
    };

    kind        what;
    source_span span;
};

// The list of a function, a struct or a union, after the `keyword` found from `start` on
struct region_list {
    gsl::span<const ast::region_param> declared;
    source_location                    start;
    std::string_view                   keyword;
};

// The fix giving each site the region `name`, declared in `list` first when there is one
[[nodiscard]] auto name_region_fix(const mod::module_t&         m,
                                   gsl::span<const region_site> sites,
                                   std::string_view             name,
                                   stdx::option<region_list> list) -> stdx::option<diagnostic_fix>;
// The fix bounding `param` by `shorter` in the list that declares it
[[nodiscard]] auto outlives_fix(const ast::region_param& param, std::string_view shorter)
    -> diagnostic_fix;

// The fixes for a value written over `value` and left unused: discard it, or unwrap it
[[nodiscard]] auto unused_result_fixes(const mod::module_t& m, source_span value, bool unwrappable)
    -> std::vector<diagnostic_fix>;

} // namespace ghoti::sema
