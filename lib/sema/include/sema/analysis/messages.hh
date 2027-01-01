#pragma once

#include <string>
#include <string_view>

#include <stdx/types.hh>

#include "sema/context.hh"
#include "support/big_int.hh"
#include "types/type.hh"

// Diagnostic messages shared across checks (messages.cc)
namespace ghoti::sema::analysis::messages {

constexpr std::string_view MUTABLE_TYPE_BINDING{
    "a 'type' value cannot be stored in a 'let' or 'let mut' binding; use 'const' instead"};
constexpr std::string_view METHOD_WITHOUT_BODY{
    "A method needs a body; only interface methods may omit it"};
constexpr std::string_view MUTABLE_ADDRESS_OF_IMMUTABLE{
    "Cannot take a mutable address of an immutable value"};
constexpr std::string_view MUTABLE_ADDRESS_OF_ELEMENT{
    "Cannot take a mutable address of an element of a non-mutable array or slice"};

[[nodiscard]] auto store_mismatch(const sema::context& ctx,
                                  const types::type&   from,
                                  const types::type&   to,
                                  u32                  ptr_bits) -> std::string;
[[nodiscard]] auto return_mismatch(const sema::context& ctx,
                                   const types::type&   from,
                                   const types::type&   to,
                                   u32                  ptr_bits) -> std::string;
[[nodiscard]] auto argument_mismatch(const sema::context& ctx,
                                     usize                index,
                                     const types::type&   from,
                                     const types::type&   to,
                                     std::string_view     callee,
                                     u32                  ptr_bits) -> std::string;
[[nodiscard]] auto operator_mismatch(const sema::context& ctx,
                                     std::string_view     op,
                                     const types::type&   lhs,
                                     const types::type&   rhs) -> std::string;
[[nodiscard]] auto literal_out_of_range(const sema::context& ctx, const types::type& to)
    -> std::string;
[[nodiscard]] auto value_out_of_range(const sema::context& ctx,
                                      const big_int&       value,
                                      const types::type&   to) -> std::string;
[[nodiscard]] auto condition_not_bool(const sema::context& ctx, const types::type& found)
    -> std::string;

} // namespace ghoti::sema::analysis::messages
