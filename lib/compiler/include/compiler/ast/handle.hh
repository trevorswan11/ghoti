#pragma once

#include <string_view>
#include <vector>

#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/id.hh"
#include "compiler/ast/kind.hh"
#include "compiler/syntax/builtins.hh"
#include "compiler/syntax/token_type.hh"

namespace ghoti::ast {

namespace detail {

// Checks if the provided kind is compatible with any allowed kind
template <node_kind... AllowedKinds>
[[nodiscard]] constexpr auto any_kind_compatible(node_kind kind) noexcept -> bool {
    return ((kind == AllowedKinds) || ...);
}

} // namespace detail

// A pseudo-type-safe wrapper around nodes
template <node_kind... AllowedKinds> class handle {
  public:
    constexpr explicit handle(node_id id) noexcept : id_{id} {
        ASSERT(id.is_valid(), "Attempt to create Handle from invalid NodeID");
        ASSERT(any_compatible(id.get_kind()), "Assigned invalid NodeKind to Handle");
    }

    template <node_kind... OtherKinds>
        requires(detail::any_kind_compatible<AllowedKinds...>(OtherKinds) || ...)
    constexpr handle(handle<OtherKinds...> other) noexcept : id_{*other} {}

    [[nodiscard]] static constexpr auto any_compatible(node_kind kind) noexcept -> bool {
        return detail::any_kind_compatible<AllowedKinds...>(kind);
    }

    [[nodiscard]] constexpr auto operator*() const noexcept -> node_id { return id_; }
    [[nodiscard]] constexpr auto operator->(this auto&& self) noexcept { return &self.id_; }

    [[nodiscard]] constexpr auto get_kind() const noexcept -> node_kind { return id_.get_kind(); }
    [[nodiscard]] constexpr auto get_index() const noexcept -> usize { return id_.get_index(); }
    [[nodiscard]] constexpr auto get_token_type() const noexcept -> syntax::token_type_t {
        return id_.get_token_type();
    }
    [[nodiscard]] constexpr auto get_builtin() const noexcept -> stdx::option<syntax::builtin_t> {
        return id_.get_builtin();
    }
    [[nodiscard]] auto display_name() const noexcept -> std::string_view {
        return id_.display_name();
    }
    [[nodiscard]] constexpr operator node_id() const noexcept { return id_; } // NOLINT

    template <NodeData N> [[nodiscard]] constexpr auto is() const noexcept -> bool {
        return id_.is<N>();
    }

    template <NodeData... Ns> [[nodiscard]] constexpr auto any() const noexcept -> bool {
        return id_.any<Ns...>();
    }

  private:
    [[nodiscard]] constexpr auto        is_valid() const noexcept -> bool { return id_.is_valid(); }
    [[nodiscard]] static constexpr auto make_invalid() noexcept -> handle {
        return handle{detail::INVALID_ID};
    }

    constexpr explicit handle(u64 raw) noexcept : id_{raw} {}

  private:
    node_id id_{node_id::make_invalid()};

    friend struct stdx::nullable<handle>;
};

using expr_handle = handle<node_kind::ARRAY_EXPRESSION,
                           node_kind::ASM_EXPRESSION,
                           node_kind::ASSIGNMENT_EXPRESSION,
                           node_kind::BINARY_EXPRESSION,
                           node_kind::CALL_EXPRESSION,
                           node_kind::DO_WHILE_LOOP_EXPRESSION,
                           node_kind::DOT_EXPRESSION,
                           node_kind::ENUM_EXPRESSION,
                           node_kind::FOR_LOOP_EXPRESSION,
                           node_kind::FUNCTION_EXPRESSION,
                           node_kind::IDENTIFIER_EXPRESSION,
                           node_kind::IF_EXPRESSION,
                           node_kind::INDEX_EXPRESSION,
                           node_kind::INFINITE_LOOP_EXPRESSION,
                           node_kind::CFG_VALUE_EXPRESSION,
                           node_kind::INITIALIZER_EXPRESSION,
                           node_kind::LABEL_EXPRESSION,
                           node_kind::MATCH_EXPRESSION,
                           node_kind::UNARY_EXPRESSION,
                           node_kind::UNWRAP_EXPRESSION,
                           node_kind::WITH_EXPRESSION,
                           node_kind::STEP_EXPRESSION,
                           node_kind::REFERENCE_EXPRESSION,
                           node_kind::DEREFERENCE_EXPRESSION,
                           node_kind::ADDRESS_OF_EXPRESSION,
                           node_kind::COMPTIME_EXPRESSION,
                           node_kind::IMPLICIT_ACCESS_EXPRESSION,
                           node_kind::CAPTURE_PATTERN_EXPRESSION,
                           node_kind::BOUND_PATTERN_EXPRESSION,
                           node_kind::STRING_EXPRESSION,
                           node_kind::INT_LITERAL_EXPRESSION,
                           node_kind::FLOAT_LITERAL_EXPRESSION,
                           node_kind::BOOL_EXPRESSION,
                           node_kind::VOID_EXPRESSION,
                           node_kind::UNDEFINED_EXPRESSION,
                           node_kind::NULLPTR_EXPRESSION,
                           node_kind::UNREACHABLE_EXPRESSION,
                           node_kind::ERROR_EXPRESSION,
                           node_kind::RANGE_EXPRESSION,
                           node_kind::STRUCT_EXPRESSION,
                           node_kind::UNION_EXPRESSION,
                           node_kind::INTERFACE_EXPRESSION,
                           node_kind::TYPE_EXPRESSION,
                           node_kind::WHILE_LOOP_EXPRESSION,
                           node_kind::AWAIT_EXPRESSION,
                           node_kind::MOVE_EXPRESSION>;

using identifier_handle        = handle<node_kind::IDENTIFIER_EXPRESSION>;
using discardable_ident_handle = handle<node_kind::IDENTIFIER_EXPRESSION, node_kind::DISCARDED>;
using implicit_access_handle   = handle<node_kind::IMPLICIT_ACCESS_EXPRESSION>;
using string_handle            = handle<node_kind::STRING_EXPRESSION>;
using function_handle          = handle<node_kind::FUNCTION_EXPRESSION>;

using match_pattern_handle = handle<node_kind::ARRAY_EXPRESSION,
                                    node_kind::CALL_EXPRESSION,
                                    node_kind::DOT_EXPRESSION,
                                    node_kind::FUNCTION_EXPRESSION,
                                    node_kind::IDENTIFIER_EXPRESSION,
                                    node_kind::INDEX_EXPRESSION,
                                    node_kind::UNARY_EXPRESSION,
                                    node_kind::REFERENCE_EXPRESSION,
                                    node_kind::DEREFERENCE_EXPRESSION,
                                    node_kind::ADDRESS_OF_EXPRESSION,
                                    node_kind::IMPLICIT_ACCESS_EXPRESSION,
                                    node_kind::INITIALIZER_EXPRESSION,
                                    node_kind::CAPTURE_PATTERN_EXPRESSION,
                                    node_kind::BOUND_PATTERN_EXPRESSION,
                                    node_kind::RANGE_EXPRESSION,
                                    node_kind::STRING_EXPRESSION,
                                    node_kind::INT_LITERAL_EXPRESSION,
                                    node_kind::FLOAT_LITERAL_EXPRESSION,
                                    node_kind::BOOL_EXPRESSION,
                                    node_kind::DISCARDED>;

using stmt_handle = handle<node_kind::BLOCK_STATEMENT,
                           node_kind::CFG_STATEMENT,
                           node_kind::DECL_STATEMENT,
                           node_kind::DEFER_STATEMENT,
                           node_kind::ERRDEFER_STATEMENT,
                           node_kind::DISCARD_STATEMENT,
                           node_kind::EXPRESSION_STATEMENT,
                           node_kind::IMPL_STATEMENT,
                           node_kind::IMPORT_STATEMENT,
                           node_kind::RETURN_STATEMENT,
                           node_kind::BREAK_STATEMENT,
                           node_kind::CONTINUE_STATEMENT,
                           node_kind::TEST_STATEMENT,
                           node_kind::YIELD_STATEMENT>;

struct decl_stmt;
using decl_handle   = handle<node_kind::DECL_STATEMENT>;
using block_handle  = handle<node_kind::BLOCK_STATEMENT>;
using import_handle = ast::handle<ast::node_kind::IMPORT_STATEMENT>;
using import_payload_handle =
    handle<node_kind::STRING_EXPRESSION, node_kind::IDENTIFIER_EXPRESSION>;

using member_handle = handle<node_kind::DECL_STATEMENT, node_kind::IMPORT_STATEMENT>;
using member_list   = std::vector<member_handle>;

using labeled_node_handle = handle<node_kind::DO_WHILE_LOOP_EXPRESSION,
                                   node_kind::FOR_LOOP_EXPRESSION,
                                   node_kind::IF_EXPRESSION,
                                   node_kind::INFINITE_LOOP_EXPRESSION,
                                   node_kind::MATCH_EXPRESSION,
                                   node_kind::WHILE_LOOP_EXPRESSION,
                                   node_kind::BLOCK_STATEMENT>;

} // namespace ghoti::ast

template <ghoti::ast::node_kind... Kinds> struct stdx::nullable<ghoti::ast::handle<Kinds...>> {
    [[nodiscard]] static constexpr auto invalid() noexcept -> ghoti::ast::handle<Kinds...> {
        return ghoti::ast::handle<Kinds...>::make_invalid();
    }

    [[nodiscard]] static constexpr auto is_valid(ghoti::ast::handle<Kinds...> handle) noexcept
        -> bool {
        return handle.is_valid();
    }
};

static_assert(sizeof(stdx::option<ghoti::ast::expr_handle>) == sizeof(ghoti::ast::expr_handle));
