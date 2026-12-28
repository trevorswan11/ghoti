#pragma once

#include <concepts>
#include <string>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>

#include "ast/ast.hh"
#include "ast/attributes.hh"
#include "ast/id.hh"
#include "ast/traits.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "types/alignment.hh"

namespace ghoti::mod { struct module_t; } // namespace ghoti::mod
namespace ghoti::types { class type; }    // namespace ghoti::types

namespace ghoti::sema {

// Where a name was declared, in the declaring module's own AST: a `const`/`let`/`let mut`
// declaration, or the type annotation of a parameter or aggregate field
struct declaration_ref {
    stdx::option<const mod::module_t&>  owner;
    stdx::option<ast::node_id>          decl;
    stdx::option<ast::explicit_type_id> annotation;
};

namespace detail {

// An ID-indexable side table containing attached data
template <ast::IndexableID ID, typename T> struct side_table {
    std::vector<T> values;

    // Allows a handle wrapper of a node to be used for raw ID-based tables
    template <typename U>
        requires std::convertible_to<U, ID>
    [[nodiscard]] constexpr auto operator[](this auto&& self, U id) noexcept -> auto& {
        return self.values[static_cast<ID>(id).get_index()];
    }
};

} // namespace detail

// The values a field's `@[excludes(lo..=hi)]` names, as written
struct excluded_values {
    big_int lo;
    big_int hi;

    [[nodiscard]] auto operator==(const excluded_values&) const noexcept -> bool = default;
};

// The folded result of an `@[...]` list on a declaration or function literal
struct resolved_attributes {
    bool                           discardable{false};
    bool                           releases{false}; // `@[releases]`
    stdx::option<ast::inline_mode> inlining{};
    bool                           naked{false};
    bool                           cold{false};    // `@branchHint(.cold)` opens the body
    bool                           testing{false}; // `@[testing]`: a test helper
    bool                           no_builtins{false};
    bool                           track_caller{false}; // `@[track_caller]`
    // `@[target_features(...)]`, as LLVM spells them: `+avx2`
    std::vector<std::string> target_features{};
    // An attribute whose argument names a parameter so only folds per instantiation
    stdx::option<ast::attribute_kind>    dependent{};
    stdx::option<ast::symbol_visibility> visibility{};
    stdx::option<types::alignment>       alignment{};
    // A field's `@[mark(M)]` types, in written order
    std::vector<gsl::not_null<types::type*>> markers{};
    stdx::option<excluded_values>            excludes{};
    // A field's `@[flatten]`
    bool flatten{false};

    [[nodiscard]] auto operator==(const resolved_attributes&) const noexcept -> bool = default;
};

struct side_tables {
    detail::side_table<ast::node_id, stdx::option<types::type&>>          node_types;
    detail::side_table<ast::explicit_type_id, stdx::option<types::type&>> explicit_types;

    // Allocates `size` slots in all backing vectors
    constexpr auto resize(const ast::AST::data_pool_sizes& sizes) -> void {
        node_types.values.resize(sizes.nodes_size);
        explicit_types.values.resize(sizes.types_size);
    }
};

} // namespace ghoti::sema
