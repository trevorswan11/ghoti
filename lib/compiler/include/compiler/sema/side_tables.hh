#pragma once

#include <concepts>
#include <string>
#include <vector>

#include <gsl/pointers>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/attributes.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/traits.hh"
#include "compiler/sema/alignment.hh"
#include "support/diagnostic.hh"

namespace ghoti::mod { struct module_t; } // namespace ghoti::mod

namespace ghoti::sema {

// Where a name was declared, in the declaring module's own AST: a `const`/`let`/`let mut`
// declaration, or the type annotation of a parameter or aggregate field
struct declaration_ref {
    stdx::option<mod::module_t&>        owner;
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

class type;

// The folded result of an `@[...]` list on a declaration or function literal
struct resolved_attributes {
    bool                           discardable{false};
    stdx::option<ast::inline_mode> inlining{};
    bool                           naked{false};
    bool                           cold{false};    // `@branchHint(.cold)` opens the body
    bool                           testing{false}; // `@[testing]`: a test helper
    bool                           no_builtins{false};
    // `@[target_features(...)]`, as LLVM spells them: `+avx2`
    std::vector<std::string> target_features{};
    // An attribute whose argument names a parameter so only folds per instantiation
    stdx::option<ast::attribute_kind>    dependent{};
    stdx::option<ast::symbol_visibility> visibility{};
    stdx::option<sema::alignment>        alignment{};
    // A field's `@[mark(M)]` types, in written order
    std::vector<gsl::not_null<type*>> markers{};

    [[nodiscard]] auto operator==(const resolved_attributes&) const noexcept -> bool = default;
};

struct side_tables {
    detail::side_table<ast::node_id, stdx::option<sema::type&>>          node_types;
    detail::side_table<ast::explicit_type_id, stdx::option<sema::type&>> explicit_types;

    // Used for LSP go-to-definition
    detail::side_table<ast::node_id, stdx::option<located_span>> identifier_definitions;

    // Same as `identifier_definitions`, but for identifiers used as explicit type annotations
    detail::side_table<ast::explicit_type_id, stdx::option<located_span>> explicit_type_definitions;

    // The declaration an identifier (a use, or a declared name itself) resolves to
    detail::side_table<ast::node_id, stdx::option<declaration_ref>> identifier_declarations;
    detail::side_table<ast::explicit_type_id, stdx::option<declaration_ref>>
        explicit_type_declarations;

    // Allocates `size` slots in all backing vectors
    constexpr auto resize(const ast::AST::data_pool_sizes& sizes) -> void {
        node_types.values.resize(sizes.nodes_size);
        explicit_types.values.resize(sizes.types_size);
        identifier_definitions.values.resize(sizes.nodes_size);
        explicit_type_definitions.values.resize(sizes.types_size);
        identifier_declarations.values.resize(sizes.nodes_size);
        explicit_type_declarations.values.resize(sizes.types_size);
    }
};

} // namespace ghoti::sema
