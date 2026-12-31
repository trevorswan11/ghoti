#include "sema/analysis/messages.hh"

#include <string>
#include <string_view>

#include <fmt/format.h>
#include <stdx/types.hh>

#include "sema/analysis/helpers.hh"
#include "sema/context.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "types/conversions.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace messages {

namespace {

// " (reason)" when the conversion has a named reason, else nothing
[[nodiscard]] auto reason_suffix(const sema::context& ctx,
                                 const types::type&   from,
                                 const types::type&   to,
                                 u32                  ptr_bits) -> std::string {
    if (const auto reason{types::cast_rejection_reason(from, to, ptr_bits, ctx.user_type_names)}) {
        return fmt::format(" ({})", *reason);
    }

    return {};
}

// Prevents things that say `Error` and `Error` aren't assignable
[[nodiscard]] auto same_name_suffix(const std::string& from, const std::string& to) -> std::string {
    if (from != to) { return {}; }
    return fmt::format("; these are two different types named '{}'", from);
}

} // namespace

auto store_mismatch(const sema::context& ctx,
                    const types::type&   from,
                    const types::type&   to,
                    u32                  ptr_bits) -> std::string {
    return ctx.store_mismatch_message(from, to, ptr_bits) +
           same_name_suffix(ctx.type_display_name(from), ctx.type_display_name(to));
}

auto return_mismatch(const sema::context& ctx,
                     const types::type&   from,
                     const types::type&   to,
                     u32                  ptr_bits) -> std::string {
    const auto from_name{ctx.type_display_name(from)};
    const auto to_name{ctx.type_display_name(to)};
    return fmt::format(
        "Return value of type '{}' is not assignable to function return type '{}'{}{}",
        from_name,
        to_name,
        reason_suffix(ctx, from, to, ptr_bits),
        same_name_suffix(from_name, to_name));
}

auto argument_mismatch(const sema::context& ctx,
                       usize                index,
                       const types::type&   from,
                       const types::type&   to,
                       std::string_view     callee,
                       u32                  ptr_bits) -> std::string {
    const auto from_name{ctx.type_display_name(from)};
    const auto to_name{ctx.type_display_name(to)};
    return fmt::format(
        "Argument {} of type '{}' is not assignable to parameter type '{}' in call to '{}'{}{}",
        index,
        from_name,
        to_name,
        callee,
        reason_suffix(ctx, from, to, ptr_bits),
        same_name_suffix(from_name, to_name));
}

auto operator_mismatch(const sema::context& ctx,
                       std::string_view     op,
                       const types::type&   lhs,
                       const types::type&   rhs) -> std::string {
    return fmt::format("Operator '{}' cannot be applied to types '{}' and '{}'",
                       op,
                       ctx.type_display_name(lhs),
                       ctx.type_display_name(rhs));
}

auto literal_out_of_range(const sema::context& ctx, const types::type& to) -> std::string {
    return fmt::format("integer literal is out of range for type '{}'", ctx.type_display_name(to));
}

auto value_out_of_range(const sema::context& ctx, const big_int& value, const types::type& to)
    -> std::string {
    return fmt::format("integer value {} is out of range for type '{}'",
                       value.to_string(),
                       ctx.type_display_name(to));
}

auto condition_not_bool(const sema::context& ctx, const types::type& found) -> std::string {
    return fmt::format("Conditional branch condition must be of type 'bool'; found '{}'",
                       ctx.type_display_name(found));
}

} // namespace messages

auto operator_spelling(tag t) noexcept -> std::string_view {
    switch (t) {
    case tag::add:      return "+";
    case tag::sub:      return "-";
    case tag::mul:      return "*";
    case tag::div:      return "/";
    case tag::mod:      return "%";
    case tag::add_wrap: return "+%";
    case tag::sub_wrap: return "-%";
    case tag::mul_wrap: return "*%";
    case tag::add_sat:  return "+|";
    case tag::sub_sat:  return "-|";
    case tag::mul_sat:  return "*|";
    case tag::shl_sat:  return "<<|";
    case tag::shl_wrap: return "<<%";
    case tag::shl:      return "<<";
    case tag::shr:      return ">>";
    case tag::bit_and:  return "&";
    case tag::bit_or:   return "|";
    case tag::bit_xor:  return "^";
    case tag::neg:      return "-";
    case tag::neg_wrap: return "-%";
    case tag::bit_not:  return "~";
    case tag::cmp_eq:   return "==";
    case tag::cmp_ne:   return "!=";
    case tag::cmp_lt:   return "<";
    case tag::cmp_le:   return "<=";
    case tag::cmp_gt:   return ">";
    case tag::cmp_ge:   return ">=";
    default:            return tag_name(t);
    }
}

} // namespace ghoti::sema::analysis
