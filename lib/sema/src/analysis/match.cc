#include "match.hh"

#include <algorithm>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "bounds.hh"
#include "drops.hh"
#include "gir/instruction.hh"
#include "index.hh"
#include "module/sema/error.hh"
#include "modules.hh"
#include "packed.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/fixes.hh"
#include "sema/pattern.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/int128.hh"
#include "support/string_utils.hh"
#include "types/aggregates.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace pattern = sema::pattern;

namespace {

// Whether any arm captures by reference or pointer, aliasing the scrutinee
[[nodiscard]] auto holds_alias(const std::vector<pattern::row_input>& rows) -> bool {
    return std::ranges::any_of(rows, [](const pattern::row_input& row) {
        return std::ranges::any_of(pattern::captures_of(*row.root), [](const auto& site) {
            return site.capture.modifier.is_ref() || site.capture.modifier.is_ptr();
        });
    });
}

// Whether a capture may write through what it aliases
[[nodiscard]] auto holds_mutable_alias(const std::vector<pattern::row_input>& rows) -> bool {
    return std::ranges::any_of(rows, [](const pattern::row_input& row) {
        return std::ranges::any_of(pattern::captures_of(*row.root), [](const auto& site) {
            const auto modifier{site.capture.modifier};
            return modifier.is_mutable_ref() || modifier.is_mutable_ptr() || modifier.is_poly();
        });
    });
}

// Everything a bit-packed field's sub-pattern binds lives in bit-packed storage
auto mark_bit_packed(pattern::node& n) -> void {
    for (auto& site : n.captures) { site.place_is_bit_packed = true; }
    for (auto& sub : n.children) { mark_bit_packed(*sub.pattern); }
}

[[nodiscard]] auto make_node(pattern::node_kind kind, types::type& type) -> pattern::node_ptr {
    auto out{stdx::make_nullable_box<pattern::node>(
        pattern::node{.source = stdx::none, .value_type = &type})};
    out->kind = kind;
    return out;
}

// Whether two alternatives bind the same names with the same types
[[nodiscard]] auto same_names(const auto& lhs, const auto& rhs) -> bool {
    return std::ranges::equal(lhs, rhs, [](const auto& l, const auto& r) {
        return l.first == r.first && types::is_same_unqualified(*l.second, *r.second);
    });
}

// Every arm's alternatives as rows in the order they're tried, the catch-all arm's last
struct arm_rows {
    std::vector<pattern::row_input> rows;
    std::vector<inst_id>            patterns;
};

[[nodiscard]] auto rows_in_order(const auto&                                        arms,
                                 const std::vector<std::vector<pattern::node_ptr>>& patterns,
                                 stdx::option<u32> catch_all) -> arm_rows {
    arm_rows   out;
    const auto add_arm{[&](usize a) {
        for (usize i{0}; i < patterns[a].size(); ++i) {
            out.rows.emplace_back<pattern::row_input>(
                {.arm = a, .root = patterns[a][i].get(), .guarded = !arms[a].guard.empty()});
            out.patterns.emplace_back(*as_inst(arms[a].patterns[i]));
        }
    }};
    for (usize a{0}; a < arms.size(); ++a) {
        if (catch_all != a) { add_arm(a); }
    }
    if (catch_all) { add_arm(*catch_all); }
    return out;
}

// The value an `unroll` arm's copy names as a constant, when `name` is its capture
[[nodiscard]] auto unrolled_constant(const auto& arm, std::string_view name)
    -> stdx::option<operand> {
    if (!arm.unrolled_value || arm.unrolled_name != name) { return stdx::none; }
    return operand{*arm.unrolled_value};
}

// A destructuring's first arm binds names it declares again after the match from their paths
[[nodiscard]] auto destructures(u32 match_flags) -> bool {
    return (match_flags & flags::MATCH_BINDING) != 0 && (match_flags & flags::MATCH_CAPTURE) == 0;
}

// A destructuring's `else` arm, which has to leave since nothing its pattern binds has a value
[[nodiscard]] auto binding_else(bool binding, const auto& arms) -> stdx::option<u32> {
    if (!binding || arms.size() < 2) { return stdx::none; }
    return 1U;
}

// The smallest and largest values of an integer type, for a range pattern with an open end
[[nodiscard]] auto int_bounds(const types::type& t, u32 ptr_bits) -> std::pair<big_int, big_int> {
    const u32  bits{t.get_kind() == types::type_kind::INT ? types::int_width(t) : ptr_bits};
    const bool is_signed{types::is_signed_integer(t)};
    return {big_int::min_of(bits, is_signed), big_int::max_of(bits, is_signed)};
}

// Whether the comptime `value` of `type` is one `node` matches
[[nodiscard]] auto matches(const ip::pool& pool, const pattern::node& node, ip::index value)
    -> bool {
    const auto& v{pool.value_at(value)};
    switch (node.kind) {
    case pattern::node_kind::WILDCARD:   return true;
    case pattern::node_kind::BOOL_VALUE: {
        const auto b{v.data.as_opt<bool>()};
        return b && *b == node.boolean;
    }
    case pattern::node_kind::ENUM_VALUE:
    case pattern::node_kind::INT_RANGE:  {
        const auto i{int_of(v)};
        return i && node.lo <= *i && *i <= node.hi;
    }
    case pattern::node_kind::VARIANT: {
        const auto un{v.data.as_opt<ip::union_value>()};
        return un && un->active_field == node.name;
    }
    default: return false;
    }
}

} // namespace

auto match::capture_name(const ast::capture_t& capture) const -> std::string_view {
    const auto name{a_.u_.source->ast.get_as_opt<ast::identifier_expr>(*capture.payload)};
    return name ? name->name : std::string_view{};
}

auto match::match_arms(inst_id inst) -> std::vector<match_arm> {
    auto rec{a_.record(inst)};
    rec.skip_ref().skip_u32();
    for (u32 i{0}, listed{rec.count()}; i < listed; ++i) { rec.skip_ref().skip_str(); }
    rec.skip_index();
    std::vector<match_arm> arms;
    const auto             count{rec.count()};
    for (u32 i{0}; i < count; ++i) {
        const auto patterns{rec.refs_field()};
        const auto pattern_body{rec.body_field()};
        const auto guard{rec.body_field()};
        const auto body{rec.body_field()};
        arms.emplace_back<match_arm>(
            {.patterns = patterns, .pattern_body = pattern_body, .guard = guard, .body = body});
    }

    return arms;
}

auto match::pattern_operand(gsl::span<const inst_id> body, const source& src) -> result<operand> {
    const auto value{[&] -> result<operand> {
        const auto scope{a_.comptime_scope()};
        const auto out{TRY(a_.analyze_body(body))};
        if (!out.yielded) {
            a_.jump_.reset();
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   "A match pattern is a value; it can't return or break");
        }
        return *out.yielded;
    }()};
    if (!value && value.error() == stop::RUNTIME) { return a_.comp_.needs_runtime(a_.u_, src); }

    return value;
}

auto match::pattern_value(gsl::span<const inst_id> body, types::type& type, const source& src)
    -> result<ip::index> {
    const auto known{TRY(pattern_operand(body, src))};
    if (type.get_kind() == types::type_kind::ARRAY &&
        a_.type_of(known).get_kind() == types::type_kind::ARRAY) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_MATCH_PATTERN,
            fmt::format("A value of type '{}' can only be matched through its parts",
                        a_.comp_.ctx().type_display_name(type)));
    }

    const auto typed{TRY(a_.coerce_known(known, type, src))};
    if (const auto literal{typed.as_opt<enum_literal>()}) { return a_.literal_value(*literal); }
    return a_.require_comptime(typed, src);
}

auto match::pattern_capture(inst_id pat) const -> const ast::capture_t& {
    const auto  id{*a_.src_of(pat).as_opt<ast::node_id>()};
    const auto& tree{a_.u_.source->ast};
    if (const auto bound{tree.get_as_opt<ast::bound_pattern_expr>(id)}) { return bound->capture; }
    return tree.get_as<ast::capture_pattern_expr>(id).capture;
}

auto match::pattern_node(inst_id pat, types::type& type, bool place_is_const, bool top_level)
    -> result<pattern::node_ptr> {
    const auto& src{a_.src_of(pat)};
    const auto& pool{a_.comp_.constants()};
    const auto  t{a_.mod().tag_of(pat)};

    // `&pat` matches `pat` through a reference and `^pat` through a pointer, and with `mut` only
    // one reaching a mutable value
    const auto through{[&](bool reaches_pointer, bool referent_mutable) -> result<inst_id> {
        const auto bits{a_.mod().data_of(pat).un.aux};
        const bool pointer_pattern{(bits & flags::PAT_THROUGH_POINTER) != 0};
        const auto op{pointer_pattern ? "^" : "&"};
        if (pointer_pattern != reaches_pointer) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                fmt::format("A `{}` pattern matches through a {}, but '{}' is a {}; "
                            "write `{}` instead",
                            op,
                            pointer_pattern ? "pointer" : "reference",
                            a_.comp_.ctx().type_display_name(type),
                            reaches_pointer ? "pointer" : "reference",
                            reaches_pointer ? "^" : "&"));
        }
        if ((bits & flags::MUT) != 0 && (bits & flags::POLY) == 0 && !referent_mutable) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                fmt::format("A `{}mut` pattern needs to reach a mutable value, but "
                            "'{}' reaches a constant one",
                            op,
                            a_.comp_.ctx().type_display_name(type)));
        }
        return *as_inst(a_.mod().data_of(pat).un.operand);
    }};

    // A `&T` is looked through by everything but a capture of the reference itself
    if (const auto referenced{type.get_data().as_opt<types::reference>()};
        referenced && t != tag::pat_capture && t != tag::pat_wildcard) {
        if (t == tag::pat_bound) {
            const auto& d{a_.mod().data_of(pat)};
            auto inner{TRY(pattern_node(*as_inst(d.bin.lhs), type, place_is_const, top_level))};
            if (const auto cap{as_inst(d.bin.rhs)}) {
                inner->captures.emplace_back(
                    pattern_capture(*cap), type, place_is_const, false, a_.deref_depth_ > 0);
            }

            return inner;
        }

        auto&      referent{referenced->underlying};
        const auto inner{t == tag::pat_deref ? TRY(through(false, !type.is_constant())) : pat};
        ++a_.deref_depth_;
        const auto leave_deref{gsl::finally([this] { --a_.deref_depth_; })};
        auto       sub{TRY(pattern_node(inner, referent, type.is_constant(), top_level))};
        auto       out{make_node(pattern::node_kind::DEREF, type)};
        out->children.emplace_back(0, "", referent, false, std::move(sub));
        return out;
    }

    switch (t) {
    case tag::pat_wildcard: return make_node(pattern::node_kind::WILDCARD, type);
    case tag::pat_capture:  {
        auto rec{a_.record(pat)};
        rec.skip_str().skip_u32().skip_u32();
        const auto sub{rec.ref_field()};
        auto       out{sub ? TRY(pattern_node(*as_inst(*sub), type, place_is_const, top_level))
                           : make_node(pattern::node_kind::WILDCARD, type)};
        out->captures.emplace_back(
            pattern_capture(pat), type, place_is_const, false, a_.deref_depth_ > 0);
        return out;
    }
    case tag::pat_bound: {
        const auto& d{a_.mod().data_of(pat)};
        const auto  inner_pat{*as_inst(d.bin.lhs)};

        // `.ok |x|` reads like it binds the payload, but binds the whole union
        if (const auto ut{type.get_data().as_opt<types::union_t>()};
            ut && a_.mod().tag_of(inner_pat) == tag::pat_value) {
            auto       rec{a_.record(inner_pat)};
            const auto body{rec.body_field()};
            if (!body.empty() && a_.mod().tag_of(body.front()) == tag::implicit_access) {
                const auto name{a_.mod().string(a_.mod().data_of(body.front()).str)};
                const auto at{std::ranges::find(ut->field_names, name)};
                if (at != ut->field_names.end() &&
                    ut->type_at(static_cast<usize>(at - ut->field_names.begin())).get_kind() !=
                        types::type_kind::VOID_) {
                    return a_.comp_.report(
                        a_.u_,
                        a_.src_of(inner_pat),
                        sema::error::ILLEGAL_MATCH_PATTERN,
                        fmt::format("'.{0} |x|' would bind the whole union; write '.{0}(|x|)' "
                                    "for the payload or '.{0}(_) |x|' for the union",
                                    name));
                }
            }
        }

        auto out{TRY(pattern_node(inner_pat, type, place_is_const, top_level))};
        if (const auto cap{as_inst(d.bin.rhs)}) {
            out->captures.emplace_back(
                pattern_capture(*cap), type, place_is_const, false, a_.deref_depth_ > 0);
        }

        return out;
    }
    case tag::pat_init:  return aggregate_pattern(pat, type, place_is_const);
    case tag::pat_call:  return variant_pattern(pat, type, place_is_const);
    case tag::pat_value: {
        auto       rec{a_.record(pat)};
        const auto body{rec.body_field()};

        // `.name` against a tagged union names one of its fields
        if (const auto ut{type.get_data().as_opt<types::union_t>()}) {
            ASSERT(!ut->is_untagged && !body.empty(),
                   "only a tagged union is matched, by a variant pattern with its name");

            // A qualified `U.none` names the variant through the union type itself
            std::string name;
            if (a_.mod().tag_of(body.front()) == tag::implicit_access) {
                name = a_.mod().string(a_.mod().data_of(body.front()).str);
            } else if (const auto yielded{a_.mod().tag_of(body.back()) == tag::yield
                                              ? as_inst(a_.mod().data_of(body.back()).un.operand)
                                              : stdx::none};
                       yielded && a_.mod().tag_of(*yielded) == tag::field_val) {
                auto       field{a_.record(*yielded)};
                const auto object_ref{*field.ref_field()};
                const auto field_name{field.str_field()};
                const auto scope{a_.comptime_scope()};
                const auto at{std::ranges::find(body, *yielded)};
                DISCARD(TRY(a_.analyze_body(
                    body.first(static_cast<usize>(std::distance(body.begin(), at))))));
                const auto object{a_.comptime_value(TRY(a_.resolve(object_ref, src)))};
                if (object && pool.is_type(*object) &&
                    types::is_same_unqualified(pool.type_at(*object), type)) {
                    name = field_name;
                }
            }
            if (name.empty()) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::ILLEGAL_MATCH_PATTERN,
                    "Match arm may only name a variant of the union in this context");
            }

            const auto index{TRY(a_.field_index(type, name, src))};
            auto&      payload{ut->type_at(index)};
            auto       out{make_node(pattern::node_kind::VARIANT, type)};
            out->index = index;
            out->name  = ut->field_names[index];
            if (payload.get_kind() != types::type_kind::VOID_) {
                out->children.emplace_back(index,
                                           out->name,
                                           payload,
                                           false,
                                           make_node(pattern::node_kind::WILDCARD, payload));
            }

            return out;
        }

        // A string against bytes tests them one by one
        const bool bytes{type.get_kind() == types::type_kind::SLICE ||
                         type.get_kind() == types::type_kind::ARRAY};
        if (bytes && !body.empty() && a_.mod().tag_of(body.front()) == tag::str) {
            const auto text{TRY(pattern_operand(body, src))};
            if (const auto known{a_.comptime_value(text)}) {
                return string_pattern(pat, *known, type);
            }
        }

        // A float arm matches when the subject `==` its literal, rounded first
        if (types::is_float(type.get_kind()) ||
            type.get_kind() == types::type_kind::COMPTIME_FLOAT) {
            const auto known{TRY(known_pattern(body, type, src))};
            if (known && !a_.float_arms_.empty() && !a_.float_arms_.back().insert(*known).second) {
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::ILLEGAL_MATCH_PATTERN,
                                       fmt::format("This match arm pattern can never match; an "
                                                   "earlier arm has its value once rounded to '{}'",
                                                   a_.comp_.ctx().type_display_name(type)));
            }
            return opaque_pattern(pat, type, top_level);
        }

        if (type.get_data().is<types::struct_t>() || bytes) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                fmt::format("A value of type '{}' can only be matched through its parts",
                            a_.comp_.ctx().type_display_name(type)));
        }

        const auto known{TRY(known_pattern(body, type, src))};
        if (!known) { return opaque_pattern(pat, type, top_level); }
        if (pool.is_type(*known)) {
            // Only a type is matched against a type
            if (type.get_kind() != types::type_kind::TYPE) {
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::ILLEGAL_MATCH_PATTERN,
                                       fmt::format("A type can't match a value of type '{}'",
                                                   a_.comp_.ctx().type_display_name(type)));
            }
            return opaque_pattern(pat, type, true);
        }
        const auto  value{*known};
        const auto& data{pool.value_at(value).data};
        if (type.get_kind() == types::type_kind::BOOL) {
            const auto boolean{data.as_opt<bool>()};
            if (!boolean) { return opaque_pattern(pat, type, true); }
            auto out{make_node(pattern::node_kind::BOOL_VALUE, type)};
            out->boolean = *boolean;
            return out;
        }

        const auto number{int_of(pool, value)};
        if (!number) { return opaque_pattern(pat, type, true); }
        if (type.get_kind() == types::type_kind::ENUM) {
            const auto n{a_.comp_.nominal_of(type)};
            ASSERT(n, "Sema declares every nominal type it reaches");

            const auto at{std::ranges::find(n->enum_values, *number)};
            if (at == n->enum_values.end()) { return opaque_pattern(pat, type, true); }
            auto out{make_node(pattern::node_kind::ENUM_VALUE, type)};
            out->index = static_cast<usize>(at - n->enum_values.begin());
            out->name  = type.get_data().as<types::enum_t>().variant_names[out->index];
            out->lo    = *number;
            out->hi    = *number;
            return out;
        }

        if (!types::is_integer(type.get_kind())) { return opaque_pattern(pat, type, true); }

        auto out{make_node(pattern::node_kind::INT_RANGE, type)};
        out->lo = *number;
        out->hi = *number;
        return out;
    }
    case tag::pat_range: {
        // A float range is compared at runtime, like a float value
        if (types::is_float(type.get_kind())) { return opaque_pattern(pat, type, top_level); }

        // An untyped number is compared to both ends, which it has no type to bound
        if (type.get_kind() == types::type_kind::COMPTIME_INT) {
            auto range{a_.record(pat)};
            if (range.body_field().empty() || range.body_field().empty()) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::ILLEGAL_MATCH_PATTERN,
                    "An open-ended range needs a value with a fixed integer type");
            }
            return opaque_pattern(pat, type, top_level);
        }
        if (!types::is_integer(type.get_kind())) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                "Range patterns are only valid when matching on an integer, byte or float value");
        }

        auto       rec{a_.record(pat)};
        const auto lo_body{rec.body_field()};
        const auto hi_body{rec.body_field()};
        const bool inclusive{(rec.u32_field() & flags::INCLUSIVE) != 0};
        const auto [min, max]{int_bounds(type, a_.comp_.ptr_bits())};
        const auto lo{lo_body.empty() ? stdx::option<ip::index>{}
                                      : TRY(known_pattern(lo_body, type, src))};
        const auto hi{hi_body.empty() ? stdx::option<ip::index>{}
                                      : TRY(known_pattern(hi_body, type, src))};

        // An end is a number, which a type passed through for a type match never is
        for (const auto end : {lo, hi}) {
            if (end && pool.is_type(*end)) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::ILLEGAL_MATCH_PATTERN,
                    fmt::format("A range pattern's ends are values; found the type '{}'",
                                a_.comp_.ctx().type_display_name(pool.type_at(*end))));
            }
        }

        // An end only known at runtime is compared there
        if ((!lo_body.empty() && !lo) || (!hi_body.empty() && !hi)) {
            return opaque_pattern(pat, type, top_level);
        }

        // A bounded body may not know what an end is
        const auto first{lo ? int_of(pool, *lo) : stdx::option<big_int>{min}};
        const auto last{hi ? int_of(pool, *hi) : stdx::option<big_int>{max}};
        if (!first || !last) { return opaque_pattern(pat, type, true); }

        auto out{make_node(pattern::node_kind::INT_RANGE, type)};
        out->lo = *first;
        out->hi = *last;
        if (hi) { out->hi = inclusive ? *last : *last - big_int{i128{1}}; }

        if (out->hi < out->lo) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                !inclusive && hi && out->hi + big_int{i128{1}} == out->lo
                    ? fmt::format("Range pattern `{0}..{0}` is empty, since `..` "
                                  "stops before its upper bound; write `{0}..={0}` "
                                  "to match `{0}`",
                                  out->lo.to_string())
                    : std::string{"Range pattern is empty; its lower bound exceeds "
                                  "its upper bound"});
        }

        return out;
    }
    case tag::pat_deref: {
        // A pointer is opaque to every other pattern, so `^pat` is how one matches what it reaches
        if (const auto ptr{type.get_data().as_opt<types::pointer>()}) {
            auto&      pointee{ptr->underlying};
            const auto inner{TRY(through(true, !type.is_constant()))};
            ++a_.deref_depth_;
            const auto leave_deref{gsl::finally([this] { --a_.deref_depth_; })};
            auto       sub{TRY(pattern_node(inner, pointee, type.is_constant(), top_level))};
            auto       out{make_node(pattern::node_kind::DEREF, type)};
            out->children.emplace_back(0, "", pointee, false, std::move(sub));
            return out;
        }

        // A scrutinee reached through a reference was already looked through
        if (top_level && a_.scrutinee_through_ref_) {
            const auto inner{TRY(through(false, *a_.scrutinee_through_ref_))};
            return pattern_node(inner, type, place_is_const, top_level);
        }
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_MATCH_PATTERN,
            fmt::format(
                "A `{}` pattern matches through a {}, but '{}' is neither "
                "a reference nor a pointer",
                (a_.mod().data_of(pat).un.aux & flags::PAT_THROUGH_POINTER) != 0 ? "^" : "&",
                (a_.mod().data_of(pat).un.aux & flags::PAT_THROUGH_POINTER) != 0 ? "pointer"
                                                                                 : "reference",
                a_.comp_.ctx().type_display_name(type)));
    }
    default: break;
    }

    UNREACHABLE("AstGen builds only the patterns analyzed above");
}

auto match::known_pattern(gsl::span<const inst_id> body, types::type& type, const source& src)
    -> result<stdx::option<ip::index>> {
    // A value only known at runtime leaves nothing of its attempt behind
    const auto before{a_.comp_.speculate()};
    const auto value{[&] -> result<operand> {
        const auto scope{a_.comptime_scope()};
        const auto out{TRY(a_.analyze_body(body))};
        if (!out.yielded) {
            a_.jump_.reset();
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   "A match pattern is a value; it can't return or break");
        }
        return *out.yielded;
    }()};
    if (!value && value.error() == stop::RUNTIME) {
        a_.comp_.abandon(before);
        return stdx::option<ip::index>{};
    }

    const auto known{TRY(value)};
    if (const auto index{a_.comptime_value(known)}; index && a_.comp_.constants().is_type(*index)) {
        return stdx::option<ip::index>{*index};
    }

    // A pattern that can't be the subject's type can never match it
    const auto attempt{a_.comp_.speculate()};
    const auto typed{a_.coerce_to(known, type, src, {.what = use_site::kind::STORE})};
    if (!typed) {
        a_.comp_.abandon(attempt);

        // `.name` names a variant the enum doesn't have
        if (const auto literal{known.as_opt<enum_literal>()};
            literal && type.get_kind() == types::type_kind::ENUM) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::UNDECLARED_IDENTIFIER,
                                   fmt::format("Type '{}' has no field named '{}'",
                                               a_.comp_.ctx().type_display_name(type),
                                               a_.literal_name(*literal)));
        }
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_MATCH_PATTERN,
            fmt::format("A pattern of type '{}' can't match a value of type '{}'",
                        a_.comp_.ctx().type_display_name(a_.type_of(known)),
                        a_.comp_.ctx().type_display_name(type)));
    }

    if (const auto literal{typed->as_opt<enum_literal>()}) {
        return stdx::option<ip::index>{a_.literal_value(*literal)};
    }
    const auto value_known{TRY(a_.require_comptime(*typed, src))};
    // A bounded body's unknowns are undefined too, and each instance has a value for them
    if (!a_.comp_.checking_bounds() &&
        known_is<ip::undefined_value>(a_.comp_.constants(), value_known)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               "A match pattern can't be an undefined value");
    }
    return stdx::option<ip::index>{value_known};
}

auto match::opaque_pattern(inst_id pat, types::type& type, bool top_level)
    -> result<pattern::node_ptr> {
    const auto& src{a_.src_of(pat)};
    if (!top_level) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               "A nested pattern must be known at compile time");
    }

    const auto id{*src.as_opt<ast::node_id>()};
    a_.opaque_patterns_.insert_or_assign(id.get_index(), pat);
    auto out{make_node(pattern::node_kind::OPAQUE, type)};
    out->source = id;
    return out;
}

auto match::string_pattern(inst_id pat, ip::index text, types::type& type)
    -> result<pattern::node_ptr> {
    const auto& src{a_.src_of(pat)};
    const auto  bytes{a_.comp_.constants().value_at(text).data.as_opt<std::string>()};
    auto&       byte{type.get_kind() == types::type_kind::SLICE
                         ? type.get_data().as<types::slice>().underlying
                         : type.get_data().as<types::array>().underlying};
    const auto  byte_info{types::as_integer(byte)};
    if (!bytes || !byte_info || byte_info->bits != 8 || byte_info->is_signed) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               fmt::format("A string can't match a value of type '{}'",
                                           a_.comp_.ctx().type_display_name(type)));
    }

    auto each{make_node(pattern::node_kind::ARRAY, type)};
    for (usize i{0}; i < bytes->size(); ++i) {
        auto element{make_node(pattern::node_kind::INT_RANGE, byte)};
        element->lo = big_int{i128{static_cast<u8>((*bytes)[i])}};
        element->hi = element->lo;
        each->children.emplace_back(i, "", byte, false, std::move(element));
    }

    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        if (arr->len != bytes->size()) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   fmt::format("A string of {} bytes can't match a '{}'",
                                               bytes->size(),
                                               a_.comp_.ctx().type_display_name(type)));
        }

        return each;
    }

    auto& usize_type{a_.builtin(types::type_kind::USIZE)};
    auto  len{make_node(pattern::node_kind::INT_RANGE, usize_type)};
    len->lo = big_int{u128{bytes->size()}};
    len->hi = len->lo;
    auto out{make_node(pattern::node_kind::RECORD, type)};
    out->children.emplace_back(SLICE_LEN_FIELD, "len", usize_type, false, std::move(len));
    if (!bytes->empty()) {
        out->children.emplace_back(pattern::SLICE_BYTES_FIELD_INDEX,
                                   pattern::SLICE_BYTES_FIELD_NAME,
                                   type,
                                   false,
                                   std::move(each));
    }

    return out;
}

auto match::opaque_test(const gir::value& subject, inst_id pat) -> result<gir::value> {
    const auto& src{a_.src_of(pat)};
    auto&       bool_type{a_.builtin(types::type_kind::BOOL)};
    auto&       subject_type{*subject.type};
    const auto  side{[&](gsl::span<const inst_id> body) -> result<gir::value> {
        const auto out{TRY(a_.analyze_body(body))};
        if (!out.yielded) {
            a_.jump_.reset();
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   "A match pattern is a value; it can't return or break");
        }
        const auto typed{
            TRY(a_.coerce_to(*out.yielded, subject_type, src, {.what = use_site::kind::STORE}))};
        return a_.as_runtime(typed, src);
    }};
    const auto  compare{[&](gir::instruction_kind kind, const gir::value& bound) {
        return gir::value{a_.builder_.emit_binary(kind, subject, bound, bool_type), bool_type};
    }};

    auto rec{a_.record(pat)};
    if (a_.mod().tag_of(pat) != tag::pat_range) {
        return compare(gir::instruction_kind::EQ, TRY(side(rec.body_field())));
    }

    const auto               lo_body{rec.body_field()};
    const auto               hi_body{rec.body_field()};
    const bool               inclusive{(rec.u32_field() & flags::INCLUSIVE) != 0};
    stdx::option<gir::value> matched;
    const auto               combine{[&](const gir::value& next) {
        matched = matched ? gir::value{a_.builder_.emit_binary(
                                           gir::instruction_kind::AND, *matched, next, bool_type),
                                       bool_type}
                          : next;
    }};
    if (!lo_body.empty()) { combine(compare(gir::instruction_kind::GE, TRY(side(lo_body)))); }
    if (!hi_body.empty()) {
        combine(compare(inclusive ? gir::instruction_kind::LE : gir::instruction_kind::LT,
                        TRY(side(hi_body))));
    }

    return *matched;
}

auto match::known_opaque(const pattern::node& node, ip::index value, const source& src)
    -> result<bool> {
    auto&      pool{a_.comp_.constants()};
    const auto pat{a_.opaque_patterns_.at(node.source->get_index())};
    const auto side{[&](gsl::span<const inst_id> body) -> result<ip::index> {
        const auto known{TRY(known_pattern(body, *node.value_type, src))};
        if (!known) { return stdx::err{stop::RUNTIME}; }
        return *known;
    }};

    auto rec{a_.record(pat)};
    if (a_.mod().tag_of(pat) != tag::pat_range) {
        const auto bound{TRY(side(rec.body_field()))};
        if (bound == value) { return true; }
        if (pool.is_type(bound) || pool.is_type(value)) {
            return pool.is_type(bound) && pool.is_type(value) &&
                   &pool.type_at(bound) == &pool.type_at(value);
        }

        // Enum literals are the same only by name
        const auto named{[&](ip::index v) {
            return pool.value_at(v).data.as_opt<ip::enum_value>().transform(
                [](const ip::enum_value& e) { return e.name; });
        }};
        if (const auto lhs{named(bound)}, rhs{named(value)}; lhs || rhs) {
            return lhs && rhs && *lhs == *rhs;
        }

        const auto lhs{int_of(pool, bound)};
        const auto rhs{int_of(pool, value)};
        if (!lhs || !rhs) { return undefined_match(src); }
        return *lhs == *rhs;
    }

    const auto lo_body{rec.body_field()};
    const auto hi_body{rec.body_field()};
    const bool inclusive{(rec.u32_field() & flags::INCLUSIVE) != 0};
    const auto at{int_of(pool, value)};
    if (!at) { return undefined_match(src); }
    if (!lo_body.empty() && *at < *int_of(pool, TRY(side(lo_body)))) { return false; }
    if (!hi_body.empty()) {
        const auto hi{*int_of(pool, TRY(side(hi_body)))};
        if (inclusive ? hi < *at : !(*at < hi)) { return false; }
    }

    return true;
}

auto match::aggregate_pattern(inst_id pat, types::type& type, bool place_is_const)
    -> result<pattern::node_ptr> {
    const auto& src{a_.src_of(pat)};
    auto        rec{a_.record(pat)};

    // A qualified pattern names the type it matches, which is the matched value's
    if (const auto qualifier{rec.body_field()}; !qualifier.empty()) {
        const auto& named_type{*TRY(a_.eval_type(qualifier, src))};
        if (!types::is_same_unqualified(named_type, type)) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   fmt::format("This pattern names '{}', but the value is a '{}'",
                                               a_.comp_.ctx().type_display_name(named_type),
                                               a_.comp_.ctx().type_display_name(type)));
        }
    }

    std::vector<std::pair<std::string_view, inst_id>> entries;
    const auto                                        count{rec.count()};
    for (u32 i{0}; i < count; ++i) {
        const auto name{rec.str_field()};
        entries.emplace_back(name, *as_inst(*rec.ref_field()));
    }

    const auto mismatch{[&](const source& at, sema::error code, std::string message) {
        return a_.comp_.report(a_.u_, at, code, std::move(message));
    }};
    const auto named{
        std::ranges::count_if(entries, [](const auto& e) { return !e.first.empty(); })};

    // A `.|x|` entry is reported at its `.`, the start of what was written
    const auto written{src.as_opt<ast::node_id>().and_then(
        [&](ast::node_id id) { return a_.u_.source->ast.get_as_opt<ast::initializer_expr>(id); })};
    const auto shorthand_at{[&](usize i) -> stdx::option<ast::node_id> {
        if (!written || i >= written->initializers.size()) { return stdx::none; }
        const auto& entry{written->initializers[i]};
        if (!entry.shorthand || !entry.member) { return stdx::none; }
        return ast::node_id{*entry.member};
    }};

    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        for (usize i{0}; i < entries.size(); ++i) {
            if (const auto member{shorthand_at(i)}) {
                return mismatch(*member,
                                sema::error::ILLEGAL_MATCH_PATTERN,
                                fmt::format("An array pattern lists its elements by position; "
                                            "write `|{}|` to bind this one",
                                            entries[i].first));
            }
        }
        if (named != 0) {
            return mismatch(src,
                            sema::error::ILLEGAL_MATCH_PATTERN,
                            "An array pattern lists its elements by position");
        }

        const auto len{TRY(analyzer::known_length(arr->len))};
        if (entries.size() != len) {
            return mismatch(
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                fmt::format("Pattern has {} elements, but the array has {}", entries.size(), len));
        }

        auto  out{make_node(pattern::node_kind::ARRAY, type)};
        auto& element{arr->underlying};
        for (usize i{0}; i < entries.size(); ++i) {
            auto sub{TRY(pattern_node(entries[i].second, element, place_is_const, false))};
            out->children.emplace_back(i, "", element, false, std::move(sub));
        }

        return out;
    }

    // A tuple's pattern lists a pattern for each element, as an array's does
    if (const auto tuple{types::tuple_of(type)}) {
        for (usize i{0}; i < entries.size(); ++i) {
            if (const auto member{shorthand_at(i)}) {
                return mismatch(*member,
                                sema::error::ILLEGAL_MATCH_PATTERN,
                                fmt::format("A tuple pattern lists its elements by position; "
                                            "write `|{}|` to bind this one",
                                            entries[i].first));
            }
        }
        if (named != 0) {
            return mismatch(src,
                            sema::error::ILLEGAL_MATCH_PATTERN,
                            "A tuple pattern lists its elements by position");
        }

        const auto arity{tuple->fields.size()};
        if (entries.size() != arity) {
            return mismatch(src,
                            sema::error::ILLEGAL_MATCH_PATTERN,
                            fmt::format("Pattern has {} element{}, but the tuple has {}",
                                        entries.size(),
                                        string_utils::plural_suffix(entries.size()),
                                        arity));
        }

        auto out{make_node(pattern::node_kind::RECORD, type)};
        for (usize i{0}; i < arity; ++i) {
            auto& element{tuple->type_at(i)};
            auto  sub{TRY(pattern_node(entries[i].second, element, place_is_const, false))};
            out->children.emplace_back(i, tuple->field_names[i], element, false, std::move(sub));
        }

        return out;
    }

    const auto st{type.get_data().as_opt<types::struct_t>()};
    const auto slice{type.get_data().as_opt<types::slice>()};
    if (!st && !slice) {
        return mismatch(src,
                        sema::error::ILLEGAL_MATCH_PATTERN,
                        fmt::format("Cannot destructure a value of type '{}'",
                                    a_.comp_.ctx().type_display_name(type)));
    }

    if (named == 0 && !entries.empty()) {
        return mismatch(src,
                        sema::error::ILLEGAL_MATCH_PATTERN,
                        "A struct pattern names its fields: `.{ .x = ... }`");
    }

    TRY(a_.comp_.require_fields(a_.u_, src, type));
    // The fields a pattern names are the type's, which completion offers
    lsp_index{a_}.note_expected(src, type);
    auto                                           out{make_node(pattern::node_kind::RECORD, type)};
    ankerl::unordered_dense::set<std::string_view> seen;
    for (usize i{0}; i < entries.size(); ++i) {
        const auto& [name, sub_pat]{entries[i]};
        const auto  member{shorthand_at(i)};
        const auto& at{member ? source{*member} : a_.src_of(sub_pat)};
        if (name.empty()) {
            return mismatch(at,
                            sema::error::ILLEGAL_MATCH_PATTERN,
                            "A struct pattern names its fields: `.{ .x = ... }`");
        }

        if (!seen.insert(name).second) {
            return mismatch(at,
                            sema::error::DUPLICATE_FIELD,
                            fmt::format("Field '{}' appears twice in this pattern", name));
        }

        if (slice) {
            if (name != "len" && name != "ptr") {
                return mismatch(
                    at, sema::error::UNKNOWN_FIELD, fmt::format("A slice has no field '{}'", name));
            }

            const bool is_len{name == "len"};
            auto&      field_type{
                is_len ? a_.builtin(types::type_kind::USIZE)
                       : a_.comp_.ctx().get_slot_pointer(types::mut::CONSTANT, slice->underlying)};
            auto sub{TRY(pattern_node(sub_pat, field_type, place_is_const, false))};
            out->children.emplace_back(is_len ? SLICE_LEN_FIELD : SLICE_PTR_FIELD,
                                       name,
                                       field_type,
                                       false,
                                       std::move(sub));
            continue;
        }

        const auto index{index_of(st->field_names, name)};
        if (!index) {
            return mismatch(at,
                            sema::error::UNKNOWN_FIELD,
                            fmt::format("'{}' has no field '{}'",
                                        a_.comp_.ctx().type_display_name(type),
                                        name));
        }

        if (!a_.may_use_field(*st, *index)) {
            return mismatch(at,
                            sema::error::ILLEGAL_PRIVATE_ACCESS,
                            a_.private_field_error(type, *st, *index).message);
        }

        // The name is a use of the field, which references and rename find
        lsp_index{a_}.note_init_field(pat, name, type, *index);
        auto&      field_type{st->type_at(*index)};
        const bool is_mut_field{st->is_field_mutable(*index)};
        auto sub{TRY(pattern_node(sub_pat, field_type, place_is_const && !is_mut_field, false))};
        const bool bit_packed{st->is_bit_packed()};
        if (bit_packed) { mark_bit_packed(*sub); }
        if (is_mut_field) {
            for (auto& site : sub->captures) { site.under_mut_field = true; }
        }
        if (st->valid_of(*index)) {
            for (auto& site : sub->captures) { site.excluding_field = name; }
        }
        out->children.emplace_back(*index, name, field_type, bit_packed, std::move(sub));
    }

    return out;
}

auto match::variant_pattern(inst_id pat, types::type& type, bool place_is_const)
    -> result<pattern::node_ptr> {
    const auto& src{a_.src_of(pat)};
    const auto  ut{type.get_data().as_opt<types::union_t>()};
    if (!ut) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               fmt::format("A variant pattern matches a tagged union, not a '{}'",
                                           a_.comp_.ctx().type_display_name(type)));
    }
    if (ut->is_untagged) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               "Cannot match on an untagged union; it has no runtime tag");
    }

    // `.name(p)`, or `Union.name(p)`, whose qualifier only names the union
    auto       rec{a_.record(pat)};
    const auto callee{rec.body_field()};
    const auto args{rec.refs_field()};
    const auto name{[&] -> stdx::option<std::string_view> {
        stdx::option<std::string_view> named;
        for (const auto inst : callee) {
            if (a_.mod().tag_of(inst) == tag::implicit_access) {
                named = a_.mod().string(a_.mod().data_of(inst).str);
            } else if (a_.mod().tag_of(inst) == tag::field_val) {
                auto field{a_.record(inst)};
                field.skip_ref();
                named = field.str_field();
            }
        }

        return named;
    }()};
    if (!name) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               "Match arm may only name a variant of the union in this context");
    }

    TRY(a_.comp_.require_fields(a_.u_, src, type));
    const auto index{index_of(ut->field_names, *name)};
    if (!index) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::UNKNOWN_FIELD,
            fmt::format("Match expression contains unknown union field: {}", *name));
    }

    auto& payload{ut->type_at(*index)};

    // The variant's name answers hover and go-to-definition as its value pattern's would
    if (a_.comp_.indexing(a_.u_)) {
        for (const auto inst : callee) {
            if (a_.mod().tag_of(inst) == tag::implicit_access) {
                lsp_index{a_}.note_field(a_.src_of(inst), type, *index);
            }
        }
    }
    if (args.size() != 1) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_MATCH_PATTERN,
            fmt::format("Variant '{}' takes exactly one pattern for its payload", *name));
    }

    auto out{make_node(pattern::node_kind::VARIANT, type)};
    out->index = *index;
    out->name  = ut->field_names[*index];

    auto sub{TRY(pattern_node(*as_inst(args.front()), payload, place_is_const, false))};
    out->children.emplace_back(*index, out->name, payload, false, std::move(sub));
    return out;
}

auto match::check_match_subject(const types::type& type, const source& src) -> result<void> {
    const auto kind{type.get_kind()};

    if (const auto ut{type.get_data().as_opt<types::union_t>()}; ut && ut->is_untagged) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               "Cannot match on an untagged union; it has no runtime tag");
    }

    if (kind == types::type_kind::VOID_ || kind == types::type_kind::UNDEFINED) {
        return a_.comp_.report(
            a_.u_, src, sema::error::TYPE_MISMATCH, "Empty types cannot be matched on");
    }

    if (kind == types::type_kind::OPAQUE || kind == types::type_kind::NORETURN ||
        kind == types::type_kind::NULLPTR) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("Can only match on integers, bytes, and booleans; found '{}'",
                        a_.comp_.ctx().type_display_name(type)));
    }

    return {};
}

auto match::match_subject_of(ref operand_ref, bool comptime_match, const source& src)
    -> result<match_subject> {
    auto scrutinee{TRY([&] -> result<operand> {
        if (!comptime_match || a_.is_comptime()) { return a_.resolve_value(operand_ref, src); }
        const auto scope{a_.comptime_scope()};
        auto       evaluated{a_.reevaluate(operand_ref, src)};
        if (!evaluated && evaluated.error() == stop::RUNTIME) {
            return a_.comp_.report_runtime_need(
                a_.u_,
                stdx::none,
                sema::error::COMPTIME_EVALUATION_FAILED,
                "'match comptime' requires a compile-time-known scrutinee");
        }
        return a_.at_comptime_boundary(std::move(evaluated), src);
    }())};
    scrutinee = TRY(a_.settled(scrutinee, src, as_inst(operand_ref)));
    // An untyped `.{ ... }` is matched as the tuple or anonymous struct its values make
    if (a_.is_aggregate_literal(scrutinee)) { scrutinee = TRY(a_.concrete(scrutinee, src)); }
    const auto& scrutinee_type{a_.type_of(scrutinee)};
    if (scrutinee_type.is_poison()) { return stdx::err{stop::POISON}; }
    if (scrutinee_type.get_kind() == types::type_kind::POINTER) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("Can only match on enums, unions, structs, arrays, slices, "
                        "and certain primitive types; found '{}'",
                        a_.comp_.ctx().type_display_name(scrutinee_type)));
    }

    // A reference is matched on what it refers to, a compile-time one by the value it holds
    const auto given{scrutinee};
    if (const auto referent{TRY(a_.comptime_referent(scrutinee, src))}) {
        scrutinee = operand{*referent};
    }

    // A compile-time reference into compile-time memory is matched on what the memory holds
    if (a_.type_of(scrutinee).get_kind() == types::type_kind::REFERENCE &&
        (comptime_match || a_.is_comptime())) {
        const auto at{TRY(a_.memory_place(scrutinee, src))};
        if (!at) { return a_.comp_.needs_runtime(a_.u_, src); }
        scrutinee = a_.load_comptime(*at);
    }

    auto&      matched_type{a_.type_of(scrutinee)};
    const bool through_ref{matched_type.get_kind() == types::type_kind::REFERENCE};
    // A compile-time reference was already read through above, which a `&` pattern names too
    auto&      given_type{a_.type_of(given)};
    const auto ref_type{through_ref ? stdx::option<types::type&>{matched_type}
                        : given_type.get_kind() == types::type_kind::REFERENCE
                            ? stdx::option<types::type&>{given_type}
                            : stdx::none};

    auto& type{through_ref ? *types::pointee_of(matched_type) : matched_type};
    TRY(check_match_subject(type, src));
    return match_subject{
        .operand_ref = operand_ref,
        .given       = given,
        .scrutinee   = scrutinee,
        .type        = &type,
        .through_ref = through_ref,
        .ref_mutable = ref_type ? stdx::option<bool>{!ref_type->is_constant()} : stdx::none,
        .src         = src,
    };
}

auto match::arm_names(const pattern::node& node) -> result<arm_signature> {
    // A bit-packed field is only bound by value
    arm_signature names;
    for (const auto& site : pattern::captures_of(node)) {
        const auto how{site.capture.modifier};
        if ((how.is_ref() || how.is_ptr()) && site.place_is_bit_packed) {
            return a_.comp_.report(a_.u_,
                                   source{*site.capture.payload},
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   "A bit-packed field has no address, so it can only be "
                                   "captured by value");
        }
        if (site.excluding_field && !how.is_value() && !how.is_const_ref() && !how.is_const_ptr()) {
            return a_.comp_.report(
                a_.u_,
                source{*site.capture.payload},
                sema::error::EXCLUDED_FIELD_ADDRESS,
                fmt::format("cannot capture field '{}', which excludes some "
                            "values, where it could be written; assign the field "
                            "instead",
                            *site.excluding_field));
        }
        names.emplace_back(capture_name(site.capture), &site.value_type);
    }
    std::ranges::sort(names, {}, [](const auto& entry) { return entry.first; });
    return names;
}

auto match::check_decision_tree(const pattern::decision_tree&          tree,
                                const std::vector<pattern::row_input>& rows,
                                gsl::span<const inst_id>               row_patterns,
                                const std::vector<match_arm>&          arms,
                                stdx::option<u32>                      catch_all,
                                u32                                    match_flags,
                                const source&                          src) -> result<void> {
    // A tree cut short has paths that never reached a test, so nothing below can be trusted
    if (tree.too_complex) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               "This match is too complex to check; split it into smaller matches");
    }

    if (!tree.missing.empty() && (match_flags & flags::MATCH_BINDING) != 0) {
        // A capture's `else` runs when its value can't be unwrapped, never when a pattern misses
        const bool capture{(match_flags & flags::MATCH_CAPTURE) != 0};
        const auto advice{
            capture ? "A capture's pattern must fit every value it takes apart; capture the value "
                      "whole and `match` on it in the body"
            : arms.size() > 1
                ? "An `else` capture's pattern must take every value the pattern before it leaves"
                : "This pattern can fail, so it needs an `else` or a `match`"};
        // A `let` can add an `else`, which a capture can't
        const auto code{capture || arms.size() > 1 ? sema::error::REFUTABLE_CAPTURE_PATTERN
                                                   : sema::error::ILLEGAL_MATCH_PATTERN};
        return a_.comp_.report(
            a_.u_,
            a_.src_of(*as_inst(arms.front().patterns.front())),
            code,
            fmt::format("{}; missing: {}", advice, fmt::join(tree.missing, ", ")));
    }

    if (!tree.missing.empty()) {
        std::vector<diagnostic_fix> fixes;
        const auto                  node{src.as_opt<ast::node_id>()};
        if (auto fix{node ? sema::missing_arms_fix(*a_.u_.source, *node, tree.missing)
                          : stdx::none}) {
            fixes.emplace_back(std::move(*fix));
        }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::MISSING_FIELD,
                               fmt::format("Match expression is non-exhaustive; missing: {}",
                                           fmt::join(tree.missing, ", ")),
                               stdx::none,
                               std::move(fixes));
    }

    // A written arm an earlier one already covers never runs, unlike a catch-all left over
    for (usize i{0}; i < rows.size() && i < tree.row_reached.size(); ++i) {
        // A catch-all left over, or a value an `unroll` arm had nothing left to take, is no mistake
        const auto arm{rows[i].arm};
        if (tree.row_reached[i] || (catch_all && arm == *catch_all) || arms[arm].unrolled) {
            continue;
        }
        return a_.comp_.report(a_.u_,
                               a_.src_of(row_patterns[i]),
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               "This match arm pattern can never match; an earlier arm covers it");
    }

    return {};
}

auto match::namespace_at(ref r, bool comptime_match, const source& src)
    -> result<stdx::option<operand>> {
    const auto held{[&] -> result<operand> {
        if (!comptime_match || a_.is_comptime()) { return a_.resolve(r, src); }
        const auto scope{a_.comptime_scope()};
        return a_.reevaluate(r, src);
    }()};
    // Whatever is wrong with the value is reported as it is matched
    if (!held) {
        return held.error() == stop::RUNTIME ? result<stdx::option<operand>>{stdx::none}
                                             : stdx::err{held.error()};
    }
    if (held->is<module_ref>()) { return stdx::option<operand>{*held}; }
    const auto known{a_.comptime_value(*held)};
    return known && a_.comp_.constants().is_type(*known) ? stdx::option<operand>{operand{*known}}
                                                         : stdx::option<operand>{};
}

auto match::check_names(inst_id pat, const operand& space) -> result<void> {
    const auto& src{a_.src_of(pat)};
    const auto  t{a_.mod().tag_of(pat)};
    const auto  refuse{[&](const source& at, std::string message) {
        return a_.comp_.report(a_.u_, at, sema::error::ILLEGAL_MATCH_PATTERN, std::move(message));
    }};
    if (t == tag::pat_wildcard) { return {}; }
    if (t == tag::pat_capture) {
        auto rec{a_.record(pat)};
        rec.skip_str().skip_u32().skip_u32();
        const auto inner{rec.ref_field()};
        return inner ? check_names(*as_inst(*inner), space) : result<void>{};
    }
    if (t == tag::pat_bound) { return check_names(*as_inst(a_.mod().data_of(pat).bin.lhs), space); }
    if (t != tag::pat_init) {
        return refuse(src,
                      "A module's or a type's names are bound by a pattern like `.{ .|X| }`, "
                      "which has no value to test");
    }

    auto rec{a_.record(pat)};
    if (!rec.body_field().empty()) {
        return refuse(src, "Names are taken out of a module or a type with a plain `.{ ... }`");
    }
    const auto written{src.as_opt<ast::node_id>().and_then(
        [&](ast::node_id id) { return a_.u_.source->ast.get_as_opt<ast::initializer_expr>(id); })};
    lsp_index{a_}.note_space(src, space);
    std::vector<std::string_view> seen;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto  name{rec.str_field()};
        const auto  sub{*as_inst(*rec.ref_field())};
        const auto& at{a_.src_of(sub)};
        const bool  captures{a_.mod().tag_of(sub) == tag::pat_capture};
        if (name.empty()) {
            const auto bound{captures ? a_.record(sub).str_field() : std::string_view{"X"}};
            return refuse(
                at,
                fmt::format("A module or a type has names, not positions; write `.|{}|`", bound));
        }
        if (std::ranges::contains(seen, name)) {
            return a_.comp_.report(a_.u_,
                                   at,
                                   sema::error::DUPLICATE_FIELD,
                                   fmt::format("'{}' is already taken by this pattern", name));
        }
        seen.emplace_back(name);
        if (written && i < written->initializers.size()) {
            lsp_index{a_}.note_taken_name(written->initializers[i], name, space);
        }

        // A capture reads the name itself, which reports one that isn't there
        const bool plain{captures && [&] {
            auto capture{a_.record(sub)};
            capture.skip_str().skip_u32().skip_u32();
            return !capture.ref_field();
        }()};
        if (plain) { continue; }
        const source named{written && i < written->initializers.size() &&
                                   written->initializers[i].member
                               ? source{ast::node_id{*written->initializers[i].member}}
                               : at};
        const auto   module{space.as_opt<module_ref>()};
        const auto   member{
            TRY(module ? modules{a_}.module_member(*module, name, named)
                       : bounds{a_}.member_of(
                             a_.comp_.constants().type_at(space.as<ip::index>()), name, named))};
        if (a_.mod().tag_of(sub) == tag::pat_wildcard) { continue; }
        const auto known{a_.comptime_value(member)};
        if (member.is<module_ref>() || (known && a_.comp_.constants().is_type(*known))) {
            TRY(check_names(sub, member));
            continue;
        }
        TRY(check_irrefutable(sub, member));
    }
    return {};
}

auto match::check_irrefutable(inst_id pat, const operand& held) -> result<void> {
    auto& type{a_.type_of(held)};
    if (type.is_poison()) { return stdx::err{stop::POISON}; }
    const auto& src{a_.src_of(pat)};
    TRY(check_match_subject(type, src));
    TRY(a_.comp_.require_fields(a_.u_, src, type));
    std::vector<std::vector<pattern::node_ptr>> patterns(1);
    patterns.front().emplace_back(TRY(pattern_node(pat, type)));
    const auto                   itself{inst_ref(pat)};
    const std::vector<match_arm> arms{
        {.patterns = {&itself, 1}, .pattern_body = {}, .guard = {}, .body = {}}};
    const auto [rows, row_patterns]{rows_in_order(arms, patterns, stdx::none)};
    const auto tree{pattern::compile(rows, type, a_.comp_.ptr_bits())};
    return check_decision_tree(
        tree, rows, row_patterns, arms, stdx::none, flags::MATCH_BINDING, src);
}

auto match::analyze_match(inst_id inst) -> result<operand> {
    auto                                          rec{a_.record(inst)};
    const auto&                                   src{a_.src_of(inst)};
    const auto                                    operand_ref{rec.ref_field()};
    const auto                                    match_flags{rec.u32_field()};
    std::vector<std::pair<ref, std::string_view>> listed;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto value{*rec.ref_field()};
        listed.emplace_back(value, rec.str_field());
    }
    const auto catch_all{rec.index_field()};
    // A destructuring's check, which binds nothing itself
    const bool binding{(match_flags & flags::MATCH_BINDING) != 0};

    const bool  comptime_match{(match_flags & flags::MATCH_COMPTIME) != 0};
    const bool  unrolled{(match_flags & flags::MATCH_UNROLL) != 0};
    auto        arms{match_arms(inst)};
    const auto& ast_match{a_.u_.source->ast.get_as<ast::match_expr>(*src.as_opt<ast::node_id>())};

    // Each value listed is resolved in order, before any pattern is tested
    if ((match_flags & flags::MATCH_SUBJECTS) != 0) {
        if (unrolled) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   "An `unroll` arm takes the values of one subject, not several");
        }
        const auto& values{
            a_.u_.source->ast.get_as<ast::initializer_expr>(ast::node_id{ast_match.matcher})
                .initializers};
        std::vector<match_subject> subjects;
        for (usize i{0}; i < listed.size(); ++i) {
            const source at{ast::node_id{values[i].value}};
            auto         subject{TRY(match_subject_of(listed[i].first, comptime_match, at))};
            subject.name = listed[i].second;
            subjects.emplace_back(std::move(subject));
        }
        return analyze_subjects_match(inst, std::move(subjects), arms, match_flags, catch_all);
    }

    // A module or a type is taken apart by name, and each capture reads its own
    if (destructures(match_flags)) {
        if (const auto space{TRY(namespace_at(*operand_ref, comptime_match, src))}) {
            TRY(check_names(*as_inst(arms.front().patterns.front()), *space));
            // The flow after a match goes on from the arms that were analyzed
            TRY(a_.analyze_body(arms.front().body));
            return a_.void_value();
        }
    }

    const auto  subject{TRY(match_subject_of(*operand_ref, comptime_match, src))};
    const auto  outer_ref{std::exchange(a_.scrutinee_through_ref_, subject.ref_mutable)};
    const auto  restore_ref{gsl::finally([&] { a_.scrutinee_through_ref_ = outer_ref; })};
    const auto& scrutinee{subject.scrutinee};
    auto&       type{*subject.type};

    // No set of arms covers every float, NaN among them, so a float match needs a `_` arm
    const bool on_float{types::is_float(type.get_kind())};
    if (on_float && !catch_all) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               "A match on a float needs a `_` arm, since no set of values covers "
                               "every float");
    }
    if (on_float) { a_.float_arms_.emplace_back(); }
    const auto pop_float_arms{gsl::finally([&] {
        if (on_float) { a_.float_arms_.pop_back(); }
    })};

    // A type or an untyped number is only matched at compile time, by each pattern's value
    const bool by_value{type.get_kind() == types::type_kind::TYPE ||
                        type.get_kind() == types::type_kind::ENUM_LITERAL ||
                        types::is_comptime_numeric(type.get_kind())};
    if (by_value && (comptime_match || a_.is_comptime() || a_.comptime_value(scrutinee) ||
                     scrutinee.is<enum_literal>())) {
        if (unrolled) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                fmt::format(
                    "An `unroll` arm can't list the values of '{}'; give the subject a type",
                    a_.comp_.ctx().type_display_name(type)));
        }
        if (type.get_kind() == types::type_kind::TYPE) { TRY(check_type_match(catch_all, src)); }
        return match_by_value(arms, catch_all, scrutinee, type, src);
    }

    if (!types::is_value_type(type.get_kind()) || type.get_kind() == types::type_kind::TYPE ||
        types::is_comptime_numeric(type.get_kind())) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("Can only match on enums, unions, structs, arrays, slices, "
                        "and certain primitive types; found '{}'",
                        a_.comp_.ctx().type_display_name(type)));
    }

    TRY(a_.comp_.require_fields(a_.u_, src, type));

    // The arms' patterns, each alternative binding the same names
    std::vector<std::vector<pattern::node_ptr>> patterns(arms.size());
    for (usize a{0}; a < arms.size(); ++a) {
        stdx::option<arm_signature> expected;
        for (const auto p : arms[a].patterns) {
            auto node{TRY(pattern_node(*as_inst(p), type))};
            auto names{TRY(arm_names(*node))};
            if (!expected) {
                expected.emplace(std::move(names));
            } else if (!same_names(*expected, names)) {
                return a_.comp_.report(a_.u_,
                                       a_.src_of(*as_inst(p)),
                                       sema::error::ILLEGAL_MATCH_PATTERN,
                                       "Every alternative of a match arm must bind the same names "
                                       "with the same types");
            }

            patterns[a].emplace_back(std::move(node));
        }
    }

    if (unrolled) { TRY(unroll_arm(arms, patterns, *catch_all, type, src)); }
    const auto [rows, row_patterns]{rows_in_order(arms, patterns, catch_all)};

    if (comptime_match || a_.is_comptime()) {
        const auto root{holds_alias(rows)
                            ? TRY(comptime_scrutinee(*operand_ref, subject.given, src))
                            : stdx::none};
        return run_match(
            inst, {&*operand_ref, 1}, arms, rows, {&scrutinee, 1}, src, binding, {&root, 1});
    }

    const auto tree{pattern::compile(rows, type, a_.comp_.ptr_bits())};
    TRY(check_decision_tree(tree, rows, row_patterns, arms, catch_all, match_flags, src));

    // A capture that may write through the scrutinee keeps the match at runtime
    if (!subject.through_ref && !holds_mutable_alias(rows)) {
        if (const auto folded{TRY(fold_match(inst, arms, rows, {&*operand_ref, 1}, src))}) {
            return *folded;
        }
    }

    return emit_match(inst,
                      arms,
                      rows,
                      tree,
                      {&subject, 1},
                      src,
                      binding_else(binding, arms),
                      destructures(match_flags));
}

auto match::subjects_pattern(inst_id pat, gsl::span<const match_subject> subjects)
    -> result<pattern::node_ptr> {
    const auto& src{a_.src_of(pat)};
    const auto  t{a_.mod().tag_of(pat)};
    const bool  named{!subjects.front().name.empty()};
    const auto  shape{named ? "'.{ .name = ... }'" : "'.{ _, .none }'"};
    if (t == tag::pat_wildcard) {
        return make_node(pattern::node_kind::WILDCARD, *subjects.front().type);
    }
    if (t == tag::pat_bound || t == tag::pat_capture) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               "A match on several values has no single value to capture; capture "
                               "each one: '.{ |a|, |b| }'");
    }
    if (t != tag::pat_init) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_MATCH_PATTERN,
            fmt::format("A match on several values takes one pattern for each: {}", shape));
    }

    auto rec{a_.record(pat)};
    if (!rec.body_field().empty()) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               fmt::format("A pattern on several values names no type: {}", shape));
    }
    std::vector<std::pair<std::string_view, inst_id>> entries;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto name{rec.str_field()};
        entries.emplace_back(name, *as_inst(*rec.ref_field()));
    }

    // Each value's pattern is analyzed as a whole pattern on that value
    const auto sub_pattern{[&](usize index, inst_id entry) -> result<pattern::node_ptr> {
        const auto& subject{subjects[index]};
        const auto  outer{std::exchange(a_.scrutinee_through_ref_, subject.ref_mutable)};
        const auto  restore{gsl::finally([&] { a_.scrutinee_through_ref_ = outer; })};
        if (!a_.float_arms_.empty()) { a_.float_arms_.back().clear(); }
        return pattern_node(entry, *subject.type);
    }};

    auto out{make_node(pattern::node_kind::SUBJECTS, *subjects.front().type)};
    if (!named) {
        if (std::ranges::any_of(entries, [](const auto& e) { return !e.first.empty(); })) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                fmt::format("A match on several values takes its patterns by position: {}", shape));
        }
        if (entries.size() != subjects.size()) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                fmt::format("This pattern has {} {}, but the match has {} values",
                            entries.size(),
                            entries.size() == 1 ? "entry" : "entries",
                            subjects.size()));
        }
        for (usize i{0}; i < entries.size(); ++i) {
            auto sub{TRY(sub_pattern(i, entries[i].second))};
            out->children.emplace_back(i, "", *subjects[i].type, false, std::move(sub));
        }
        return out;
    }

    // Named values are each named at most once, and one left out matches anything
    ankerl::unordered_dense::set<std::string_view> seen;
    for (const auto& [name, entry] : entries) {
        const auto& at{a_.src_of(entry)};
        if (name.empty()) {
            return a_.comp_.report(
                a_.u_,
                at,
                sema::error::ILLEGAL_MATCH_PATTERN,
                fmt::format("A match on named values names each pattern: {}", shape));
        }
        const auto index{std::ranges::find(subjects, name, &match_subject::name)};
        if (index == subjects.end()) {
            return a_.comp_.report(a_.u_,
                                   at,
                                   sema::error::UNKNOWN_FIELD,
                                   fmt::format("This match lists no value named '{}'", name));
        }
        if (!seen.insert(name).second) {
            return a_.comp_.report(a_.u_,
                                   at,
                                   sema::error::DUPLICATE_FIELD,
                                   fmt::format("Value '{}' appears twice in this pattern", name));
        }
        const auto i{static_cast<usize>(index - subjects.begin())};
        auto       sub{TRY(sub_pattern(i, entry))};
        out->children.emplace_back(i, index->name, *index->type, false, std::move(sub));
    }
    return out;
}

void match::warn_aliased_subjects(gsl::span<const match_subject>         subjects,
                                  const std::vector<pattern::row_input>& rows) {
    // The variable a value is read from, and the fields and elements taken on the way to it. A
    // reference held by a `let` leads to what it refers to
    struct place_path {
        inst_id                  root;
        std::vector<std::string> steps;
    };
    // An index known at compile time is the same step wherever it's written
    const auto index_step{[&](ref index) {
        const auto known{a_.resolve(index, subjects.front().src)};
        const auto value{known ? a_.comptime_value(*known) : stdx::none};
        const auto number{value ? int_of(a_.comp_.constants(), *value) : stdx::none};
        return number ? fmt::format("[{}]", number->to_string())
                      : fmt::format("[?{}]", static_cast<u32>(index));
    }};
    const auto path_of{[&](ref r) -> stdx::option<place_path> {
        std::vector<std::string> steps;
        auto                     inst{as_inst(r)};
        while (inst) {
            switch (a_.mod().tag_of(*inst)) {
            case tag::load:      inst = as_inst(a_.mod().data_of(*inst).un.operand); continue;
            case tag::ref_of:    inst = as_inst(*a_.record(*inst).ref_field()); continue;
            case tag::field_val:
            case tag::field_ptr: {
                auto       field{a_.record(*inst)};
                const auto object{*field.ref_field()};
                steps.emplace_back(fmt::format(".{}", field.str_field()));
                inst = as_inst(object);
                continue;
            }
            case tag::elem_ptr: {
                auto       elem{a_.record(*inst)};
                const auto object{*elem.ref_field()};
                steps.emplace_back(index_step(*elem.ref_field()));
                inst = as_inst(object);
                continue;
            }
            case tag::elem_val: {
                const auto& d{a_.mod().data_of(*inst)};
                steps.emplace_back(index_step(d.bin.rhs));
                inst = as_inst(d.bin.lhs);
                continue;
            }
            case tag::let_value: {
                auto let{a_.record(*inst)};
                let.skip_str().skip_ref();
                const auto init{let.ref_field().and_then([](ref v) { return as_inst(v); })};
                if (init && a_.mod().tag_of(*init) == tag::ref_of) {
                    inst = init;
                    continue;
                }
                break;
            }
            case tag::param:
            case tag::alloc_mut:
            case tag::bind:
            case tag::decl_val:  break;
            default:             return stdx::none;
            }
            std::ranges::reverse(steps);
            return place_path{.root = *inst, .steps = std::move(steps)};
        }
        return stdx::none;
    }};

    // Two places overlap when one is the other or holds it
    const auto overlap{[](const place_path& lhs, const place_path& rhs) {
        if (lhs.root != rhs.root) { return false; }
        const auto common{std::min(lhs.steps.size(), rhs.steps.size())};
        return std::ranges::equal(lhs.steps | std::views::take(common),
                                  rhs.steps | std::views::take(common));
    }};

    std::vector<bool> writes(subjects.size(), false);
    std::vector<bool> aliases(subjects.size(), false);
    for (const auto& row : rows) {
        if (row.root->kind != pattern::node_kind::SUBJECTS) { continue; }
        for (const auto& c : row.root->children) {
            for (const auto& site : pattern::captures_of(*c.pattern)) {
                const auto how{site.capture.modifier};
                aliases[c.index] = aliases[c.index] || how.is_ref() || how.is_ptr();
                writes[c.index] = writes[c.index] || how.is_mutable_ref() || how.is_mutable_ptr() ||
                                  how.is_poly();
            }
        }
    }

    std::vector<stdx::option<place_path>> paths;
    for (const auto& s : subjects) { paths.emplace_back(path_of(s.operand_ref)); }
    for (usize j{1}; j < subjects.size(); ++j) {
        if (!paths[j]) { continue; }
        for (usize i{0}; i < j; ++i) {
            if (!paths[i] || !overlap(*paths[i], *paths[j])) { continue; }
            if (!(writes[i] && aliases[j]) && !(writes[j] && aliases[i])) { continue; }
            a_.comp_.report_warning(a_.u_,
                                    subjects[j].src,
                                    sema::error::ALIASED_MUTABLE_CAPTURE,
                                    "This match lists the same place twice, so a `&mut` capture of "
                                    "one changes what the other's captures see");
            return;
        }
    }
}

auto match::analyze_subjects_match(inst_id                       inst,
                                   std::vector<match_subject>    subjects,
                                   const std::vector<match_arm>& arms,
                                   u32                           match_flags,
                                   stdx::option<u32>             catch_all) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    const bool  binding{(match_flags & flags::MATCH_BINDING) != 0};
    const bool  comptime_match{(match_flags & flags::MATCH_COMPTIME) != 0};

    // A type or an untyped value is only matched at compile time, so every value must be known
    stdx::option<types::type&> by_value;
    for (const auto& s : subjects) {
        auto&      type{*s.type};
        const auto kind{type.get_kind()};
        if (kind == types::type_kind::TYPE || kind == types::type_kind::ENUM_LITERAL ||
            types::is_comptime_numeric(kind)) {
            if (!by_value) { by_value.emplace(type); }
            continue;
        }
        if (!types::is_value_type(kind)) {
            return a_.comp_.report(a_.u_,
                                   s.src,
                                   sema::error::TYPE_MISMATCH,
                                   fmt::format("Can only match on enums, unions, structs, arrays, "
                                               "slices, and certain primitive types; found '{}'",
                                               a_.comp_.ctx().type_display_name(type)));
        }
        TRY(a_.comp_.require_fields(a_.u_, s.src, type));
    }
    if (by_value && !comptime_match && !a_.is_comptime()) {
        for (const auto& s : subjects) {
            if (a_.comptime_value(s.scrutinee) || s.scrutinee.is<enum_literal>()) { continue; }
            return a_.comp_.report(
                a_.u_,
                s.src,
                sema::error::COMPTIME_EVALUATION_FAILED,
                fmt::format("A match listing a value of type '{}' runs at compile "
                            "time, but this value is only known at runtime",
                            a_.comp_.ctx().type_display_name(*by_value)));
        }
    }

    // A float value's arms are checked for repeats only within one pattern
    a_.float_arms_.emplace_back();
    const auto pop_float_arms{gsl::finally([&] { a_.float_arms_.pop_back(); })};
    std::vector<std::vector<pattern::node_ptr>> patterns(arms.size());
    for (usize a{0}; a < arms.size(); ++a) {
        stdx::option<arm_signature> expected;
        for (const auto p : arms[a].patterns) {
            auto node{TRY(subjects_pattern(*as_inst(p), subjects))};
            auto names{TRY(arm_names(*node))};
            if (!expected) {
                expected.emplace(std::move(names));
            } else if (!same_names(*expected, names)) {
                return a_.comp_.report(a_.u_,
                                       a_.src_of(*as_inst(p)),
                                       sema::error::ILLEGAL_MATCH_PATTERN,
                                       "Every alternative of a match arm must bind the same names "
                                       "with the same types");
            }
            patterns[a].emplace_back(std::move(node));
        }
    }

    const auto [rows, row_patterns]{rows_in_order(arms, patterns, catch_all)};

    warn_aliased_subjects(subjects, rows);

    std::vector<operand> scrutinees;
    std::vector<ref>     operand_refs;
    for (const auto& s : subjects) {
        scrutinees.emplace_back(s.scrutinee);
        operand_refs.emplace_back(s.operand_ref);
    }
    if (comptime_match || a_.is_comptime() || by_value) {
        std::vector<stdx::option<comptime_alias>> roots;
        roots.reserve(subjects.size());
        for (const auto& s : subjects) {
            roots.emplace_back(holds_alias(rows)
                                   ? TRY(comptime_scrutinee(s.operand_ref, s.given, s.src))
                                   : stdx::none);
        }
        return run_match(inst, operand_refs, arms, rows, scrutinees, src, binding, roots);
    }

    std::vector<pattern::subject> columns;
    columns.reserve(subjects.size());
    for (const auto& s : subjects) {
        columns.emplace_back<pattern::subject>({.value_type = s.type, .name = s.name});
    }
    const auto tree{pattern::compile(rows, columns, a_.comp_.ptr_bits())};
    TRY(check_decision_tree(tree, rows, row_patterns, arms, catch_all, match_flags, src));

    // A capture that may write through a value keeps the match at runtime
    const bool through_ref{
        std::ranges::any_of(subjects, [](const match_subject& s) { return s.through_ref; })};
    if (!through_ref && !holds_mutable_alias(rows)) {
        if (const auto folded{TRY(fold_match(inst, arms, rows, operand_refs, src))}) {
            return *folded;
        }
    }

    return emit_match(inst,
                      arms,
                      rows,
                      tree,
                      subjects,
                      src,
                      binding_else(binding, arms),
                      destructures(match_flags));
}

auto match::fold_match(inst_id                                      inst,
                       const std::vector<match_arm>&                arms,
                       const std::vector<sema::pattern::row_input>& rows,
                       gsl::span<const ref>                         operand_refs,
                       const source& src) -> result<stdx::option<operand>> {
    // A failure only means the match runs at runtime, so nothing it records is kept
    const auto before{a_.comp_.speculate()};
    const auto folding{a_.comp_.folding_scope(a_.comp_.folds_for_runtime() || !a_.is_comptime())};
    const auto folded{[&] -> result<operand> {
        const auto                                scope{a_.comptime_scope()};
        std::vector<operand>                      scrutinees;
        std::vector<stdx::option<comptime_alias>> roots;
        for (const auto r : operand_refs) {
            const auto scrutinee{TRY(a_.reevaluate(r, src))};
            roots.emplace_back(holds_alias(rows) ? TRY(comptime_scrutinee(r, scrutinee, src))
                                                 : stdx::none);
            scrutinees.emplace_back(scrutinee);
        }
        return run_match(inst, operand_refs, arms, rows, scrutinees, src, false, roots);
    }()};
    a_.comp_.abandon(before);

    // An arm that leaves the match, like a `return`, stays for runtime
    const bool jumped{a_.jump_.has_value()};
    a_.jump_.reset();
    if (jumped || !folded) { return stdx::option<operand>{}; }

    // Only a match whose value is a number or `bool` folds
    const auto index{a_.comptime_value(*folded)};
    if (!index) { return stdx::option<operand>{}; }
    const auto kind{a_.type_of(*folded).get_kind()};
    if (kind != types::type_kind::BOOL && !types::is_integer(kind) && !types::is_float(kind) &&
        !types::is_comptime_numeric(kind)) {
        return stdx::option<operand>{};
    }

    return stdx::option<operand>{*folded};
}

auto match::unroll_arm(std::vector<match_arm>&                      arms,
                       std::vector<std::vector<pattern::node_ptr>>& patterns,
                       u32                                          arm,
                       types::type&                                 type,
                       const source&                                src) -> result<void> {
    auto&       pool{a_.comp_.constants()};
    const auto& written{*patterns[arm].front()};
    const auto  site{written.captures.empty()
                         ? stdx::option<pattern::capture_site>{}
                         : stdx::option<pattern::capture_site>{written.captures.front()}};
    const bool  named{site && ast::node_id{*site->capture.payload}.is<ast::identifier_expr>()};
    const auto  name{named ? capture_name(site->capture) : std::string_view{}};

    // Each value with the constant its arm names, or none when the arm binds a payload
    std::vector<std::pair<pattern::node_ptr, stdx::option<ip::index>>> copies;
    const auto constant{[&](pattern::node_ptr node, ip::index value) -> result<void> {
        if (site && (site->capture.modifier.is_ref() || site->capture.modifier.is_ptr())) {
            return a_.comp_.report(a_.u_,
                                   *site->capture.payload,
                                   sema::error::ILLEGAL_RVALUE_CAPTURE,
                                   "An `unroll` arm names each value as a constant, so it captures "
                                   "by value");
        }
        copies.emplace_back(std::move(node), value);
        return {};
    }};

    const auto ut{type.get_data().as_opt<types::union_t>()};
    if (ut && !ut->is_untagged) {
        TRY(a_.comp_.require_fields(a_.u_, src, type));
        for (usize i{0}; i < ut->field_names.size(); ++i) {
            auto& payload{ut->type_at(i)};
            auto  sub{make_node(pattern::node_kind::WILDCARD, payload)};
            if (site) {
                sub->captures.emplace_back<pattern::capture_site>({
                    .capture             = site->capture,
                    .value_type          = payload,
                    .place_is_const      = site->place_is_const,
                    .place_is_bit_packed = site->place_is_bit_packed,
                    .behind_deref        = site->behind_deref,
                });
            }
            auto variant{make_node(pattern::node_kind::VARIANT, type)};
            variant->index = i;
            variant->name  = ut->field_names[i];
            variant->children.emplace_back(i, variant->name, payload, false, std::move(sub));
            copies.emplace_back(std::move(variant), stdx::none);
        }
    } else if (type.get_kind() == types::type_kind::ENUM) {
        const auto& et{type.get_data().as<types::enum_t>()};
        if (et.non_exhaustive) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                "An `unroll` arm can't list every value of a non-exhaustive enum");
        }
        const auto n{a_.comp_.nominal_of(type)};
        ASSERT(n, "Sema declares every nominal type it reaches");
        for (usize i{0}; i < n->enum_values.size(); ++i) {
            auto value{make_node(pattern::node_kind::ENUM_VALUE, type)};
            value->index = i;
            value->name  = et.variant_names[i];
            value->lo    = n->enum_values[i];
            value->hi    = n->enum_values[i];
            TRY(constant(std::move(value), pool.intern(n->enum_values[i], type)));
        }
    } else if (type.get_kind() == types::type_kind::BOOL) {
        for (const bool b : {true, false}) {
            auto value{make_node(pattern::node_kind::BOOL_VALUE, type)};
            value->boolean = b;
            TRY(constant(std::move(value), pool.intern(b, type)));
        }
    } else if (types::is_integer(type.get_kind())) {
        const auto [lo, hi]{int_bounds(type, a_.comp_.ptr_bits())};
        const auto limit{a_.comp_.limits().unroll};
        if (hi - lo >= big_int{static_cast<i128>(limit)}) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_MATCH_PATTERN,
                fmt::format("An `unroll` arm takes at most {} values, fewer than '{}' holds; "
                            "raise it with `@setEvalUnrollLimit`",
                            limit,
                            a_.comp_.ctx().type_display_name(type)));
        }
        for (auto v{lo}; v <= hi; v = v + big_int{i128{1}}) {
            auto value{make_node(pattern::node_kind::INT_RANGE, type)};
            value->lo = v;
            value->hi = v;
            TRY(constant(std::move(value), intern_int(pool, v, type)));
        }
    } else {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               fmt::format("An `unroll` arm lists the values of an enum, a tagged "
                                           "union, a `bool` or a small integer, not of '{}'",
                                           a_.comp_.ctx().type_display_name(type)));
    }

    // The first copy keeps the written arm's place, the catch-all tried last; the rest follow it
    const auto base{arms[arm]};
    const auto mark{[&](match_arm& copy, const stdx::option<ip::index>& value) {
        copy.unrolled       = true;
        copy.unrolled_value = value;
        copy.unrolled_name  = name;
    }};
    for (usize i{0}; i < copies.size(); ++i) {
        auto& [node, value]{copies[i]};
        if (i == 0) {
            mark(arms[arm], value);
            patterns[arm].clear();
            patterns[arm].emplace_back(std::move(node));
            continue;
        }
        auto copy{base};
        mark(copy, value);
        arms.emplace_back(copy);
        patterns.emplace_back().emplace_back(std::move(node));
    }
    return {};
}

auto match::check_type_match(stdx::option<u32> catch_all, const source& src) -> result<void> {
    const auto& ast_match{a_.u_.source->ast.get_as<ast::match_expr>(*src.as_opt<ast::node_id>())};
    for (const auto& arm : ast_match.arms) {
        if (!arm.guard) { continue; }
        return a_.comp_.report(a_.u_,
                               source{*arm.guard},
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               "A 'match' on a type can't take a guard");
    }

    if (!catch_all) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MATCH_PATTERN,
                               "A 'match' on a type requires a catch-all '_' arm");
    }

    for (const auto& arm : ast_match.arms) {
        for (const auto p : arm.patterns) {
            const ast::node_id at{p};
            const auto         capture{a_.u_.source->ast.get_as_opt<ast::capture_pattern_expr>(at)};
            if ((!capture || capture->is_bare_discard) && !at.is<ast::bound_pattern_expr>()) {
                continue;
            }
            return a_.comp_.report(a_.u_,
                                   source{at},
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   "A 'match' on a type cannot bind a capture");
        }
    }

    return {};
}

auto match::match_by_value(const std::vector<match_arm>& arms,
                           stdx::option<u32>             catch_all,
                           const operand&                scrutinee,
                           types::type&                  type,
                           const source&                 src) -> result<operand> {
    const auto literal{scrutinee.as_opt<enum_literal>()};
    const auto value{literal ? a_.literal_value(*literal)
                             : TRY(a_.require_comptime(scrutinee, src))};
    auto&      pool{a_.comp_.constants()};
    const auto same{[&](ip::index pattern) {
        if (pattern == value) { return true; }
        if (pool.is_type(pattern) || pool.is_type(value)) {
            return pool.is_type(pattern) && pool.is_type(value) &&
                   &pool.type_at(pattern) == &pool.type_at(value);
        }

        const auto lhs{int_of(pool, pattern)};
        const auto rhs{int_of(pool, value)};
        return lhs && rhs && *lhs == *rhs;
    }};

    // The catch-all arm is tried last, whatever its place
    std::vector<usize> order;
    for (usize a{0}; a < arms.size(); ++a) {
        if (catch_all != a) { order.emplace_back(a); }
    }

    // Whether one pattern takes the value, with the names its captures bind to it
    using bindings = std::vector<std::pair<std::string_view, operand>>;
    const auto hits{[&](this const auto& self, inst_id pat, bindings& names) -> result<bool> {
        const auto t{a_.mod().tag_of(pat)};
        if (t == tag::pat_wildcard) { return true; }

        // A capture takes the whole value, which is known, so it never aliases where it lives
        const auto bind{[&](inst_id at) -> result<void> {
            const auto& capture{pattern_capture(at)};
            if (capture.modifier.is_ref() || capture.modifier.is_ptr()) {
                return a_.comp_.report(a_.u_,
                                       a_.src_of(at),
                                       sema::error::ILLEGAL_MATCH_PATTERN,
                                       "A type or untyped value is captured as a value, without a "
                                       "reference or pointer modifier");
            }
            names.emplace_back(capture_name(capture), operand{value});
            return {};
        }};
        if (t == tag::pat_capture) {
            auto rec{a_.record(pat)};
            rec.skip_str().skip_u32().skip_u32();
            const auto sub{rec.ref_field()};
            if (sub && !TRY(self(*as_inst(*sub), names))) { return false; }
            TRY(bind(pat));
            return true;
        }
        if (t == tag::pat_bound) {
            const auto& d{a_.mod().data_of(pat)};
            if (!TRY(self(*as_inst(d.bin.lhs), names))) { return false; }
            if (const auto cap{as_inst(d.bin.rhs)}) { TRY(bind(*cap)); }
            return true;
        }

        // An untyped number is in a range when it is within both of its bounds
        if (t == tag::pat_range) {
            auto       range{a_.record(pat)};
            const auto lo_body{range.body_field()};
            const auto hi_body{range.body_field()};
            const bool inclusive{(range.u32_field() & flags::INCLUSIVE) != 0};
            if (lo_body.empty() || hi_body.empty()) {
                return a_.comp_.report(a_.u_,
                                       a_.src_of(pat),
                                       sema::error::ILLEGAL_MATCH_PATTERN,
                                       "An open-ended range needs a value with a fixed integer "
                                       "type");
            }

            const auto bound{[&](gsl::span<const inst_id> body) -> result<stdx::option<big_int>> {
                const auto known{a_.comptime_value(TRY(pattern_operand(body, a_.src_of(pat))))};
                if (!known || pool.is_type(*known)) { return stdx::option<big_int>{}; }
                return int_of(pool, *known);
            }};
            const auto lo{TRY(bound(lo_body))};
            const auto hi{TRY(bound(hi_body))};
            const auto at{pool.is_type(value) ? stdx::none : int_of(pool, value)};
            return lo && hi && at && *at >= *lo && (inclusive ? *at <= *hi : *at < *hi);
        }

        if (t != tag::pat_value) {
            return a_.comp_.report(a_.u_,
                                   a_.src_of(pat),
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   "A type or untyped value is matched only by values, captures "
                                   "and `_`");
        }

        auto       rec{a_.record(pat)};
        const auto body{rec.body_field()};

        // A type's arms name types, which are compared as they are
        if (type.get_kind() == types::type_kind::TYPE) {
            const auto known{a_.comptime_value(TRY(pattern_operand(body, a_.src_of(pat))))};
            if (!known || !pool.is_type(*known)) {
                return a_.comp_.report(
                    a_.u_,
                    a_.src_of(pat),
                    sema::error::ILLEGAL_MATCH_PATTERN,
                    "A 'match' on a type expects every arm pattern to be a type");
            }
            return same(*known);
        }

        return same(TRY(pattern_value(body, type, a_.src_of(pat))));
    }};

    if (catch_all) { order.emplace_back(*catch_all); }
    for (const auto a : order) {
        const auto& arm{arms[a]};
        bindings    names;
        bool        hit{false};
        for (const auto p : arm.patterns) {
            names.clear();
            if (TRY(hits(*as_inst(p), names))) {
                hit = true;
                break;
            }
        }

        if (!hit) { continue; }
        bind_arm_names(arm, [&](std::string_view name) -> stdx::option<operand> {
            const auto found{std::ranges::find_if(
                names, [&](const auto& entry) { return entry.first == name; })};
            if (found == names.end()) { return stdx::none; }
            return found->second;
        });

        // A guard picks between arms the value alike, so it is known when they are picked
        if (!arm.guard.empty()) {
            const auto passed{[&] -> result<operand> {
                const auto scope{a_.comptime_scope()};
                const auto out{TRY(a_.analyze_body(arm.guard))};
                if (!out.yielded) {
                    a_.jump_.reset();
                    return a_.comp_.report(
                        a_.u_,
                        src,
                        sema::error::ILLEGAL_CONTROL_FLOW,
                        "A match guard yields a `bool`; it can't return or break");
                }
                return *out.yielded;
            }()};
            if (!passed && passed.error() == stop::RUNTIME) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::COMPTIME_EVALUATION_FAILED,
                    "A guard in a 'match comptime' must be known at compile time");
            }
            const auto guard_value{TRY(passed)};
            if (!TRY(a_.known_bool(guard_value, src))) { continue; }
        }

        const auto out{TRY(a_.analyze_body(arm.body))};
        if (a_.jump_ || (!a_.is_comptime() && a_.terminated())) { return a_.void_value(); }
        return out.yielded.value_or(a_.void_value());
    }

    return a_.comp_.report(
        a_.u_, src, sema::error::COMPTIME_EVALUATION_FAILED, "No match arm matched the value");
}

template <typename Lookup> void match::bind_arm_names(const match_arm& arm, Lookup&& lookup) {
    for (const auto inst : arm.pattern_body) {
        if (a_.mod().tag_of(inst) != tag::bind) { continue; }
        auto       rec{a_.record(inst)};
        const auto name{rec.str_field()};
        if (auto value{lookup(name)}) {
            if (a_.comp_.indexing(a_.u_)) { lsp_index{a_}.note_type(inst, *value); }
            a_.values_.insert_or_assign(inst, std::move(*value));
            if (!a_.is_comptime()) { drops{a_}.note_emitted(inst); }
        }
    }
}

auto match::undefined_match(const source& src) -> stdx::err<stop> {
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::COMPTIME_EVALUATION_FAILED,
                           "A match reads an undefined value at compile time");
}

auto match::known_match(const pattern::node&                                 node,
                        ip::index                                            value,
                        std::vector<std::pair<std::string_view, ip::index>>& bound,
                        const source&                                        src,
                        const stdx::option<comptime_alias>&                  at) -> result<bool> {
    auto& pool{a_.comp_.constants()};

    // A `&v` or `^v` capture binds the address of where its value lives
    const auto bind_captures{[&] -> result<void> {
        for (const auto& site : node.captures) {
            if (!site.capture.modifier.is_ref() && !site.capture.modifier.is_ptr()) {
                bound.emplace_back(capture_name(site.capture), value);
                continue;
            }

            // A known value nothing writes through gives an address that holds it
            if (!at) {
                auto& alias{*TRY(capture_type(
                    site, {.is_const = true, .is_addressable = false, .is_poly = false}))};
                bound.emplace_back(
                    capture_name(site.capture),
                    pool.intern(ip::address_value{.symbol = {}, .pointee = {value}}, alias));
                continue;
            }

            auto& alias{*TRY(capture_type(site, at->access))};
            bound.emplace_back(capture_name(site.capture), a_.memory_address(at->place, alias));
        }

        return {};
    }};
    const auto child_at{[&](usize index, types::type& type) -> stdx::option<comptime_alias> {
        if (!at) { return stdx::none; }
        auto inner{*at};
        inner.place.path.emplace_back(comptime_step{static_cast<u32>(index), &type});
        return inner;
    }};

    // A type is only taken whole, by a wildcard or a capture
    if (pool.is_type(value)) {
        if (node.kind == pattern::node_kind::OPAQUE && !TRY(known_opaque(node, value, src))) {
            return false;
        }

        if (node.kind != pattern::node_kind::WILDCARD && node.kind != pattern::node_kind::OPAQUE) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   "A type is matched only by a type and `_`");
        }

        TRY(bind_captures());
        return true;
    }

    const auto& data{pool.value_at(value).data};
    const auto  child_values{[&] -> result<std::vector<stdx::option<ip::index>>> {
        switch (node.kind) {
        case pattern::node_kind::VARIANT: {
            const auto un{data.as_opt<ip::union_value>()};
            if (!un) { return std::vector<stdx::option<ip::index>>{}; }
            // A void payload holds nothing, but is matched and captured as the void it is
            if (un->payload.empty()) {
                if (node.children.empty()) { return std::vector<stdx::option<ip::index>>{}; }
                return std::vector<stdx::option<ip::index>>{
                    pool.intern(ip::void_value{}, *node.children.front().pattern->value_type)};
            }
            return std::vector<stdx::option<ip::index>>{un->payload.front()};
        }
        case pattern::node_kind::RECORD:
        case pattern::node_kind::ARRAY:  {
            // A string's length, and its bytes one by one
            if (const auto text{data.as_opt<std::string>()}) {
                const auto bytes{*text};
                auto&      usize_type{a_.builtin(types::type_kind::USIZE)};
                auto&      byte{a_.comp_.ctx().get_int(8, false)};
                std::vector<stdx::option<ip::index>> out;
                for (const auto& c : node.children) {
                    if (node.kind == pattern::node_kind::ARRAY) {
                        out.emplace_back(c.index < bytes.size()
                                             ? stdx::option<ip::index>{pool.intern(
                                                   u64{static_cast<u8>(bytes[c.index])}, byte)}
                                             : stdx::none);
                    } else if (c.index == SLICE_LEN_FIELD) {
                        out.emplace_back(pool.intern(u64{bytes.size()}, usize_type));
                    } else if (c.index == pattern::SLICE_BYTES_FIELD_INDEX) {
                        out.emplace_back(value);
                    } else {
                        UNREACHABLE("a slice's record pattern names only its length and bytes");
                    }
                }
                return out;
            }

            const auto agg{data.as_opt<ip::aggregate_value>()};
            if (!agg) { return stdx::err{undefined_match(src).error()}; }

            // A known slice's elements, its length, and the address of its elements
            if (node.value_type->get_kind() == types::type_kind::SLICE) {
                std::vector<stdx::option<ip::index>> out;
                for (const auto& c : node.children) {
                    if (node.kind == pattern::node_kind::ARRAY) {
                        out.emplace_back(c.index < agg->elements.size() ? agg->elements[c.index]
                                                                        : stdx::none);
                    } else if (c.index == SLICE_LEN_FIELD) {
                        out.emplace_back(pool.intern(u64{agg->elements.size()},
                                                     a_.builtin(types::type_kind::USIZE)));
                    } else if (c.index == pattern::SLICE_BYTES_FIELD_INDEX) {
                        out.emplace_back(value);
                    } else {
                        std::vector<ip::index> pointee;
                        for (const auto& e : agg->elements) {
                            if (!e) { return stdx::err{undefined_match(src).error()}; }
                            pointee.emplace_back(*e);
                        }
                        out.emplace_back(pool.intern(
                            ip::address_value{.symbol = {}, .pointee = std::move(pointee)},
                            c.value_type));
                    }
                }
                return out;
            }

            std::vector<stdx::option<ip::index>> out;
            out.reserve(node.children.size());
            for (const auto& c : node.children) {
                out.emplace_back(c.index < agg->elements.size() ? agg->elements[c.index]
                                                                : stdx::none);
            }
            return out;
        }
        case pattern::node_kind::DEREF: {
            // A reference field is matched on what it refers to
            const auto referent{TRY(a_.comptime_referent(operand{value}, src))};
            if (!referent) { return stdx::err{a_.comp_.needs_runtime(a_.u_, src).error()}; }
            return std::vector<stdx::option<ip::index>>{*referent};
        }
        default: return std::vector<stdx::option<ip::index>>{};
        }
    }};

    if (!node.children.empty() || node.kind == pattern::node_kind::RECORD ||
        node.kind == pattern::node_kind::ARRAY) {
        if (node.kind == pattern::node_kind::VARIANT && !matches(pool, node, value)) {
            return false;
        }

        const auto values{TRY(child_values())};
        for (usize i{0}; i < node.children.size(); ++i) {
            const auto child{i < values.size() ? values[i] : stdx::none};
            if (!child) { return undefined_match(src); }
            const auto& c{node.children[i]};
            const auto  inner{node.kind == pattern::node_kind::VARIANT
                                  ? child_at(node.index, *c.pattern->value_type)
                              : data.is<std::string>() ? stdx::none
                                                       : child_at(c.index, *c.pattern->value_type)};
            if (!TRY(known_match(*c.pattern, *child, bound, src, inner))) { return false; }
        }
    } else if (node.kind == pattern::node_kind::OPAQUE) {
        if (!TRY(known_opaque(node, value, src))) { return false; }
    } else if (!matches(pool, node, value)) {
        return false;
    }

    TRY(bind_captures());
    return true;
}

auto match::run_match(inst_id                                       inst,
                      gsl::span<const ref>                          subjects,
                      const std::vector<match_arm>&                 arms,
                      const std::vector<pattern::row_input>&        rows,
                      gsl::span<const operand>                      scrutinees,
                      const source&                                 src,
                      bool                                          binding,
                      gsl::span<const stdx::option<comptime_alias>> roots) -> result<operand> {
    const auto&            pool{a_.comp_.constants()};
    std::vector<ip::index> values;
    for (const auto& scrutinee : scrutinees) {
        const auto literal{scrutinee.as_opt<enum_literal>()};
        const auto value{literal ? a_.literal_value(*literal)
                                 : TRY(a_.require_comptime(scrutinee, src))};
        // Any arm may take a value a generic body's check leaves unknown, so none is judged
        if (a_.comp_.indexes_branches() && a_.is_unknown(scrutinee)) {
            std::vector<stdx::option<types::type&>> yielded;
            for (const auto& arm : arms) {
                bind_arm_names(arm, [&](std::string_view name) -> stdx::option<operand> {
                    auto constant{unrolled_constant(arm, name)};
                    return constant ? std::move(constant) : stdx::option<operand>{scrutinee};
                });
                yielded.emplace_back(a_.index_unjudged(arm.body));
            }
            return a_.unjudged_value(yielded);
        }
        // An undefined value matches no arm, not even `_`
        if (!pool.is_type(value) && pool.value_at(value).data.is<ip::undefined_value>()) {
            return undefined_match(src);
        }
        values.emplace_back(value);
    }

    // A row on several values matches when each value it constrains does
    const auto row_matches{
        [&](const pattern::row_input&                            row,
            std::vector<std::pair<std::string_view, ip::index>>& bound) -> result<bool> {
            if (row.root->kind != pattern::node_kind::SUBJECTS) {
                if (values.size() > 1) { return true; }
                return known_match(*row.root, values.front(), bound, src, roots.front());
            }
            for (const auto& c : row.root->children) {
                if (!TRY(known_match(*c.pattern, values[c.index], bound, src, roots[c.index]))) {
                    return false;
                }
            }
            return true;
        }};
    for (const auto& row : rows) {
        std::vector<std::pair<std::string_view, ip::index>> bound_names;
        if (!TRY(row_matches(row, bound_names))) { continue; }
        const auto& arm{arms[row.arm]};
        bind_arm_names(arm, [&](std::string_view name) -> stdx::option<operand> {
            const auto found{std::ranges::find_if(
                bound_names, [&](const auto& entry) { return entry.first == name; })};
            if (found == bound_names.end()) { return unrolled_constant(arm, name); }
            return operand{found->second};
        });
        if (a_.is_comptime()) {
            TRY(drops{a_}.own_captures(arm.pattern_body));
            // The prelude takes a part of what it tests without writing `move`
            if (a_.comp_.is_prelude_source(a_.u_) &&
                !TRY(drops{a_}.captured_parts(*row.root)).empty()) {
                for (const auto subject : subjects) {
                    // The parts of one being taken apart are read out of it next
                    const auto root{drops{a_}.root_of(subject)};
                    if (root && drops{a_}.is_taken_apart(*root)) { continue; }
                    TRY(drops{a_}.leave_known(subject));
                }
            }
        }

        // A guard that fails moves on to the next row
        if (!arm.guard.empty()) {
            const auto out{TRY(a_.analyze_body(arm.guard))};
            if (!out.yielded) {
                a_.jump_.reset();
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::ILLEGAL_CONTROL_FLOW,
                                       "A match guard yields a `bool`; it can't return or break");
            }
            const auto passed{TRY(a_.coerce_to(*out.yielded,
                                               a_.builtin(types::type_kind::BOOL),
                                               src,
                                               {.what = use_site::kind::STORE}))};
            if (!TRY(a_.known_bool(passed, src))) { continue; }
        }

        TRY(note_taken(inst, row.arm, rows, subjects));
        const auto end_subjects{gsl::finally([&] { a_.subject_scopes_.pop_back(); })};
        const auto out{TRY(a_.analyze_body(arm.body))};
        if (a_.jump_ || (!a_.is_comptime() && a_.terminated())) { return a_.void_value(); }
        return out.yielded.value_or(a_.void_value());
    }

    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::COMPTIME_EVALUATION_FAILED,
                           binding ? "This value doesn't fit the pattern it's being taken apart by"
                                   : "No match arm matched the value");
}

auto match::comptime_scrutinee(ref operand_ref, const operand& scrutinee, const source& src)
    -> result<stdx::option<comptime_alias>> {
    // A reference is taken apart in the memory it refers to
    auto& type{a_.type_of(scrutinee)};
    if (type.get_kind() == types::type_kind::REFERENCE) {
        const auto memory{TRY(a_.memory_place(scrutinee, src))};
        if (!memory) { return stdx::none; }
        const bool is_poly{type.is_poly() || TRY(names_poly_param(operand_ref, src))};
        return comptime_alias{
            .place  = *memory,
            .access = {.is_const = type.is_constant(), .is_addressable = true, .is_poly = is_poly}};
    }

    // A named one is taken apart where it lives
    const auto inst{as_inst(operand_ref)};
    const bool reads{inst && a_.mod().tag_of(*inst) == tag::load};
    const auto held{TRY(a_.resolve(reads ? a_.mod().data_of(*inst).un.operand : operand_ref, src))};
    if (const auto p{held.as_opt<comptime_place>()}) {
        // A `let mut` is read through a load, a `let` array of `mut` elements is held itself
        return comptime_alias{.place  = *p,
                              .access = {.is_const       = !reads && a_.type_of(held).is_constant(),
                                         .is_addressable = true,
                                         .is_poly        = false}};
    }

    // Anything else is taken apart in a copy, which only read-only captures may alias
    const auto value{a_.comptime_value(scrutinee)};
    if (!value) { return stdx::none; }
    return comptime_alias{.place = a_.comp_.new_alloc({.type     = type,
                                                       .contents = {.whole = *value, .parts = {}},
                                                       .frame    = a_.frame_,
                                                       .runtime_depth = a_.absolute_runtime_depth(),
                                                       .keeps_comptime_type = false}),
                          .access = {.is_const = true, .is_addressable = false, .is_poly = false}};
}

auto match::names_poly_param(ref r, const source& src) -> result<bool> {
    const auto inst{as_inst(r)};
    if (!inst || a_.mod().tag_of(*inst) != tag::param) { return false; }
    auto rec{a_.record(*inst)};
    rec.skip_str();
    const auto type_body{rec.body_field()};
    if (type_body.empty()) { return false; }
    return TRY(a_.eval_type(type_body, src))->is_poly();
}

auto match::scrutinee_address(ref            operand_ref,
                              const operand& scrutinee,
                              types::type&   type,
                              bool           aggregate,
                              bool           aliased,
                              const source&  src) -> result<match_root> {
    // A reference is taken apart where it points
    const auto& scrutinee_type{a_.type_of(scrutinee)};
    if (scrutinee_type.get_kind() == types::type_kind::REFERENCE) {
        const auto ref_value{TRY(a_.as_runtime(scrutinee, src))};
        return match_root{.address = gir::value{ref_value.data, type},
                          .access  = {.is_const       = scrutinee_type.is_constant(),
                                      .is_addressable = true,
                                      .is_poly        = scrutinee_type.is_poly()}};
    }

    // A named aggregate is taken apart where it lives, anything else from a copy
    const auto inst{as_inst(operand_ref)};
    const auto names_storage{[&] {
        if (!inst) { return false; }
        switch (a_.mod().tag_of(*inst)) {
        case tag::param:
        case tag::let_value:
        case tag::bind:
        case tag::decl_val:  return true;
        default:             return false;
        }
    }()};
    const auto in_place{[](const place& p) {
        return match_root{
            .address = p.address,
            .access  = {.is_const = !p.is_mutable, .is_addressable = true, .is_poly = false}};
    }};
    // A named scalar is matched in place when a capture aliases it
    const bool reads_storage{inst && a_.mod().tag_of(*inst) == tag::load};
    if (!aggregate && aliased && (names_storage || reads_storage)) {
        return in_place(TRY(a_.address_of(operand_ref, src)));
    }

    if (aggregate) {
        if (names_storage) { return in_place(TRY(a_.address_of(operand_ref, src))); }
        if (inst && a_.mod().tag_of(*inst) == tag::load) {
            return in_place(TRY(a_.address_of(a_.mod().data_of(*inst).un.operand, src)));
        }

        // A field of named storage is matched where it lives
        if (scrutinee.is<place>() || scrutinee.is<slot_value>()) {
            return in_place(TRY(a_.operand_address(scrutinee, src)));
        }
    }

    // A value with no storage, an aggregate one included, is matched in a copy

    const auto value{TRY(a_.as_runtime(scrutinee, src))};
    return match_root{.address = a_.spill(value, *value.type, false).address,
                      .access  = {.is_const = true, .is_addressable = false, .is_poly = false}};
}

auto match::capture_type(const pattern::capture_site& site, capture_access root)
    -> result<gsl::not_null<types::type*>> {
    const auto modifier{site.capture.modifier};
    if (!modifier.is_ref() && !modifier.is_ptr()) { return &site.value_type; }

    // A temporary's read-only views stay valid since its value is spilled once
    const bool wants_mutable{modifier.is_mutable_ref() || modifier.is_mutable_ptr()};
    return alias_type(modifier,
                      site.value_type,
                      {.is_const = site.place_is_const ||
                                   (!site.behind_deref && !site.under_mut_field && root.is_const),
                       .is_addressable = site.behind_deref || root.is_addressable || !wants_mutable,
                       .is_poly        = root.is_poly},
                      "value",
                      *site.capture.payload);
}

auto match::alias_type(ast::type_modifier modifier,
                       types::type&       value_type,
                       capture_access     access,
                       std::string_view   what,
                       const source&      src) -> result<gsl::not_null<types::type*>> {
    if (!modifier.is_ref() && !modifier.is_ptr()) { return &value_type; }
    if (!access.is_addressable) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_RVALUE_CAPTURE,
                               fmt::format("Cannot capture a temporary {} by {}; only a plain "
                                           "value capture is allowed here since it has no storage "
                                           "of its own",
                                           what,
                                           modifier.is_ptr() ? "pointer" : "reference"));
    }

    const bool wants_mutable{modifier.is_mutable_ref() || modifier.is_mutable_ptr()};
    if (wants_mutable && access.is_const) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ASSIGNMENT_TO_CONST,
                               fmt::format("Cannot capture an immutable {} by mutable {}",
                                           what,
                                           modifier.is_mutable_ref() ? "reference" : "pointer"));
    }

    if (modifier.is_poly() && !access.is_poly) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_POLY_MUTABILITY,
            fmt::format("A `{}` capture needs its {} reached through a `mut?` parameter",
                        modifier.is_poly_ref() ? "&mut?" : "^mut?",
                        what));
    }

    auto&      ctx{a_.comp_.ctx()};
    const auto mut{*types::mut::from_type_modifier(modifier)};
    return modifier.is_ref() ? &ctx.get_reference(mut, value_type)
                             : &ctx.get_slot_pointer(mut, value_type);
}

auto match::occurrence_address(const match_lowering& m, usize occ) -> result<gir::value> {
    const auto& at{m.tree.occurrences[occ]};
    if (!at.parent) { return m.roots.front(); }
    if (at.step == pattern::step_kind::SUBJECT) { return m.roots[at.index]; }
    const auto parent{TRY(occurrence_address(m, *at.parent))};
    auto&      field_type{*at.value_type};
    switch (at.step) {
    case pattern::step_kind::PAYLOAD: return a_.union_payload(parent, at.index, field_type);
    case pattern::step_kind::FIELD:
        // A bit-packed field has no address of its own, so a test reads a copy
        if (at.bit_packed) {
            auto&       parent_type{*m.tree.occurrences[*at.parent].value_type};
            const place whole{.address = parent, .pointee = &parent_type, .is_mutable = false};
            const auto  read{
                packed{a_}.packed_read(packed{a_}.packed_place(whole, at.index, field_type))};
            return a_.spill(read, field_type, false).address;
        }
        break;
    case pattern::step_kind::DEREF: {
        auto&            ref_type{*m.tree.occurrences[*at.parent].value_type};
        const gir::value held{a_.builder_.emit_load(gir::value{parent.data, ref_type}, ref_type),
                              ref_type};
        // A `^` pattern reads through a pointer, which may be null
        TRY(a_.check_not_null(held, m.src));
        return gir::value{held.data, field_type};
    }
    case pattern::step_kind::SLICE_BYTES: {
        auto&      slice_type{*m.tree.occurrences[*at.parent].value_type};
        auto&      ptr_type{a_.comp_.ctx().get_slot_pointer(
            types::mut::CONSTANT, slice_type.get_data().as<types::slice>().underlying)};
        const auto ptr_at{a_.builder_.emit_get_element_ptr(
            parent, {a_.usize_constant(SLICE_PTR_FIELD)}, ptr_type)};
        return gir::value{a_.builder_.emit_load(gir::value{ptr_at, ptr_type}, ptr_type), ptr_type};
    }
    default: break;
    }

    return gir::value{
        a_.builder_.emit_get_element_ptr(parent, {a_.usize_constant(at.index)}, field_type),
        field_type};
}

auto match::emit_decision(const match_lowering& m, usize node) -> result<void> {
    auto&       bool_type{a_.builtin(types::type_kind::BOOL)};
    auto&       i32_type{a_.comp_.ctx().get_int(32, true)};
    auto&       pool{a_.comp_.constants()};
    const auto& d{m.tree.nodes[node]};

    // A test's branch weights follow the arm it leads straight to
    const auto hint{[&](gir::instruction& branch, usize target) {
        const auto& next{m.tree.nodes[target]};
        if (next.kind == pattern::decision_kind::LEAF) {
            a_.apply_branch_hints(branch, m.arms[next.arm].body, {});
        }
    }};

    switch (d.kind) {
    case pattern::decision_kind::FAIL: a_.builder_.emit_unreachable(); return {};
    case pattern::decision_kind::LEAF: {
        for (const auto& bind : d.bindings) {
            const auto name{capture_name(bind.capture)};
            const auto slot{std::ranges::find_if(
                m.slots[d.arm], [&](const capture_slot& s) { return s.name == name; })};
            if (slot == m.slots[d.arm].end() || slot->is_void || slot->is_unread) { continue; }
            const auto address{TRY(occurrence_address(m, bind.occ))};
            if (slot->is_alias) {
                a_.builder_.emit_store(slot->address, gir::value{address.data, *slot->type})
                    .is_initializer = true;
                continue;
            }

            const auto loaded{
                a_.builder_.emit_load(gir::value{address.data, *slot->type}, *slot->type)};
            a_.builder_.emit_store(slot->address, gir::value{loaded, *slot->type}).is_initializer =
                true;
        }

        const auto& arm{m.arms[d.arm]};
        if (arm.guard.empty()) {
            a_.emit_goto(*m.bodies[d.arm]);
            return {};
        }

        // A failed guard carries on to the rows after this one
        const auto on_fail{a_.new_segment()};
        bind_slots(m, d.arm, true);
        const auto out{TRY(a_.analyze_body(arm.guard))};
        if (!out.yielded) {
            return a_.comp_.report(a_.u_,
                                   m.src,
                                   sema::error::ILLEGAL_CONTROL_FLOW,
                                   "A match guard yields a `bool`; it can't return or break");
        }
        a_.builder_.emit_cond_goto(
            TRY(a_.condition(*out.yielded, m.src)), *m.bodies[d.arm], on_fail);
        a_.switch_to(on_fail);
        return emit_decision(m, *d.fallthrough);
    }
    case pattern::decision_kind::SEQUENCE: {
        const auto       address{TRY(occurrence_address(m, d.occ))};
        auto&            subject_type{*m.tree.occurrences[d.occ].value_type};
        const gir::value subject{
            a_.builder_.emit_load(gir::value{address.data, subject_type}, subject_type),
            subject_type};
        const auto test{TRY(opaque_test(subject, a_.opaque_patterns_.at(d.test->get_index())))};
        const auto on_true{a_.new_segment()};
        const auto on_false{a_.new_segment()};
        hint(a_.builder_.emit_cond_goto(test, on_true, on_false), d.on_true);
        a_.switch_to(on_true);
        TRY(emit_decision(m, d.on_true));
        a_.switch_to(on_false);
        return emit_decision(m, d.on_false);
    }
    case pattern::decision_kind::SWITCH: break;
    }

    const auto address{TRY(occurrence_address(m, d.occ))};
    auto&      subject_type{*m.tree.occurrences[d.occ].value_type};
    const bool is_tag{d.cases.front().kind == pattern::test_kind::TAG};
    const auto subject{[&] {
        if (!is_tag) {
            return gir::value{
                a_.builder_.emit_load(gir::value{address.data, subject_type}, subject_type),
                subject_type};
        }

        return a_.active_variant(gir::value{address.data, subject_type});
    }()};

    for (usize i{0}; i < d.cases.size(); ++i) {
        const auto& test{d.cases[i]};

        // With no fallback, the last case is the only thing left
        if (i + 1 == d.cases.size() && !d.otherwise) { return emit_decision(m, test.target); }
        const auto matched{[&] {
            const auto compare{[&](const gir::value& bound) {
                return gir::value{
                    a_.builder_.emit_binary(gir::instruction_kind::EQ, subject, bound, bool_type),
                    bool_type};
            }};
            switch (test.kind) {
            case pattern::test_kind::TAG:
                return compare(
                    a_.constant(pool.intern(static_cast<i64>(test.index), i32_type), i32_type));
            case pattern::test_kind::BOOL:
                return compare(a_.constant(pool.intern(test.boolean, bool_type), bool_type));
            case pattern::test_kind::ENUM: {
                const auto n{a_.comp_.nominal_of(subject_type)};
                return compare(a_.constant(pool.intern(n->enum_values[test.index], subject_type),
                                           subject_type));
            }
            case pattern::test_kind::INTERVAL: break;
            }

            const auto bound{[&](const big_int& v) {
                return a_.constant(intern_int(pool, v, subject_type), subject_type);
            }};
            if (test.lo == test.hi) { return compare(bound(test.lo)); }
            const auto ge{a_.builder_.emit_binary(
                gir::instruction_kind::GE, subject, bound(test.lo), bool_type)};
            const auto le{a_.builder_.emit_binary(
                gir::instruction_kind::LE, subject, bound(test.hi), bool_type)};
            return gir::value{a_.builder_.emit_binary(gir::instruction_kind::AND,
                                                      gir::value{ge, bool_type},
                                                      gir::value{le, bool_type},
                                                      bool_type),
                              bool_type};
        }()};
        const auto on_match{a_.new_segment()};
        const auto on_miss{a_.new_segment()};
        hint(a_.builder_.emit_cond_goto(matched, on_match, on_miss), test.target);
        a_.switch_to(on_match);
        TRY(emit_decision(m, test.target));
        a_.switch_to(on_miss);
    }

    return emit_decision(m, *d.otherwise);
}

auto match::slot_operand(const capture_slot& slot) -> operand {
    if (slot.is_void) { return a_.void_value(); }
    return slot_value{.address = slot.address, .type = slot.type};
}

void match::bind_slots(const match_lowering& m, usize arm, bool read_only) {
    auto& ctx{a_.comp_.ctx()};
    bind_arm_names(m.arms[arm], [&](std::string_view name) -> stdx::option<operand> {
        const auto slot{std::ranges::find_if(
            m.slots[arm], [&](const capture_slot& s) { return s.name == name; })};
        if (slot == m.slots[arm].end()) { return unrolled_constant(m.arms[arm], name); }

        // A guard only reads, so an alias capture is a read-only view while it runs
        const auto& type{*slot->type};
        const auto  pointee{types::pointee_of(type)};
        if (!read_only || !slot->is_alias || !pointee || type.is_constant()) {
            return slot_operand(*slot);
        }
        auto& view{type.get_kind() == types::type_kind::REFERENCE
                       ? ctx.get_reference(types::mut::CONSTANT, *pointee)
                       : ctx.get_slot_pointer(types::mut::CONSTANT, *pointee)};
        return operand{slot_value{.address = gir::value{slot->address.data, view}, .type = &view}};
    });
}

auto match::arms_ruled_out(usize                                  count,
                           const std::vector<pattern::row_input>& rows,
                           const operand&                         scrutinee) -> std::vector<bool> {
    std::vector<bool> ruled_out(count, false);
    const auto        known{a_.comptime_value(scrutinee)};
    if (!known) { return ruled_out; }
    const auto& value{a_.comp_.constants().value_at(*known)};
    const auto  number{int_of(value)};
    const auto  flag{value.data.as_opt<bool>()};

    // Rows are tried in order, so the first one certain to match decides the arm
    std::vector<bool>   may_match(count, false);
    stdx::option<usize> chosen;
    for (const auto& row : rows) {
        const auto& n{*row.root};
        const auto  hit{[&] -> stdx::option<bool> {
            switch (n.kind) {
            case pattern::node_kind::WILDCARD: return true;
            case pattern::node_kind::INT_RANGE:
                if (!number) { return stdx::none; }
                return n.lo <= *number && *number <= n.hi;
            case pattern::node_kind::BOOL_VALUE:
                if (!flag) { return stdx::none; }
                return n.boolean == *flag;
            default: return stdx::none;
            }
        }()};
        if (!hit || *hit) { may_match[row.arm] = true; }
        if (hit && *hit && !row.guarded) {
            chosen = row.arm;
            break;
        }
    }

    if (!chosen) { return ruled_out; }
    for (usize a{0}; a < count; ++a) { ruled_out[a] = a != *chosen && !may_match[a]; }
    return ruled_out;
}

auto match::note_copied(inst_id                                inst,
                        usize                                  arm,
                        const std::vector<pattern::row_input>& rows,
                        gsl::span<const ref>                   subjects) -> void {
    const auto note{[&](usize at, const pattern::node& node) -> void {
        if (!a_.stays_where_it_is(subjects[at])) { return; }
        const auto walk{[&](this const auto& self, const pattern::node& part) -> void {
            for (const auto& site : part.captures) {
                const auto name{capture_name(site.capture)};
                if (!name.empty() && site.capture.modifier.is_value()) {
                    a_.copied_captures_.emplace_back<analyzer::copied_capture>(
                        {.construct = inst, .arm = static_cast<u32>(arm), .name = name});
                }
            }
            for (const auto& child : part.children) {
                if (child.pattern) { self(*child.pattern); }
            }
        }};
        walk(node);
    }};
    for (const auto& row : rows) {
        if (row.arm != arm) { continue; }
        if (row.root->kind != pattern::node_kind::SUBJECTS) {
            note(0, *row.root);
            continue;
        }
        for (const auto& c : row.root->children) { note(c.index, *c.pattern); }
    }
}

auto match::covered_before(const std::vector<pattern::row_input>& rows,
                           const pattern::row_input&              row) -> std::vector<usize> {
    std::vector<usize> covered;
    for (const auto& earlier : rows) {
        if (&earlier == &row) { break; }
        const auto& root{*earlier.root};
        const bool  whole{root.children.empty() || !root.children.front().pattern ||
                          root.children.front().pattern->kind == pattern::node_kind::WILDCARD};
        if (!earlier.guarded && root.kind == pattern::node_kind::VARIANT && whole) {
            covered.emplace_back(root.index);
        }
    }
    return covered;
}

auto match::note_taken(inst_id                                inst,
                       usize                                  arm,
                       const std::vector<pattern::row_input>& rows,
                       gsl::span<const ref>                   subjects) -> result<void> {
    note_copied(inst, arm, rows, subjects);
    analyzer::subject_scope scope{.construct = inst, .subjects = {}};
    for (const auto s : subjects) {
        if (const auto value{as_inst(s)}) {
            scope.subjects.emplace_back<analyzer::tested_subject>({.value = *value, .taken = {}});
        }
    }
    // Nothing looks at these unless a subject is a temporary with something to drop
    const auto kept{[&](const analyzer::tested_subject& s) { return a_.temps_.contains(s.value); }};
    if (std::ranges::any_of(scope.subjects, kept)) {
        for (const auto& row : rows) {
            if (row.arm != arm) { continue; }
            const auto note{[&](usize at, const pattern::node& node) -> result<void> {
                const auto value{as_inst(subjects[at])};
                auto       parts{TRY(drops{a_}.captured_parts(node))};
                const auto left{TRY(drops{a_}.left_by(node, covered_before(rows, row)))};
                for (auto& subject : scope.subjects) {
                    if (value != subject.value) { continue; }
                    std::ranges::move(parts, std::back_inserter(subject.taken));
                    if (left) { subject.let_go = left; }
                }
                return {};
            }};
            if (row.root->kind != pattern::node_kind::SUBJECTS) {
                TRY(note(0, *row.root));
                continue;
            }
            for (const auto& c : row.root->children) { TRY(note(c.index, *c.pattern)); }
        }
    }
    a_.subject_scopes_.emplace_back(std::move(scope));
    return {};
}

auto match::emit_match(inst_id                                inst,
                       const std::vector<match_arm>&          arms,
                       const std::vector<pattern::row_input>& rows,
                       const pattern::decision_tree&          tree,
                       gsl::span<const match_subject>         subjects,
                       const source&                          src,
                       stdx::option<u32>                      binding_else,
                       bool                                   destructures) -> result<operand> {
    TRY(a_.require_runtime(src));
    const auto       merge{a_.new_segment()};
    std::vector<ref> tested;
    for (const auto& s : subjects) { tested.emplace_back(s.operand_ref); }

    // Which value each capture is under, the only one when a match has one
    const auto        under{[&](const pattern::row_input& row) {
        std::vector<std::pair<usize, pattern::capture_site>> out;
        if (row.root->kind != pattern::node_kind::SUBJECTS) {
            for (auto& site : pattern::captures_of(*row.root)) { out.emplace_back(0, site); }
            return out;
        }
        for (const auto& c : row.root->children) {
            for (auto& site : pattern::captures_of(*c.pattern)) { out.emplace_back(c.index, site); }
        }
        return out;
    }};
    std::vector<bool> aliased(subjects.size(), false);
    for (const auto& row : rows) {
        for (const auto& [at, site] : under(row)) {
            const auto how{site.capture.modifier};
            aliased[at] = aliased[at] || how.is_ref() || how.is_ptr();
        }
    }

    // Each value is addressed in order before the first test
    std::vector<match_root> roots;
    for (usize i{0}; i < subjects.size(); ++i) {
        const auto& s{subjects[i]};
        auto&       type{*s.type};
        const bool  aggregate{
            type.get_data().is<types::union_t>() || type.get_data().is<types::struct_t>() ||
            type.get_data().is<types::array>() || type.get_kind() == types::type_kind::SLICE};
        roots.emplace_back(
            TRY(scrutinee_address(s.operand_ref, s.scrutinee, type, aggregate, aliased[i], src)));
    }
    match_lowering m{.tree   = tree,
                     .arms   = arms,
                     .roots  = {},
                     .bodies = {},
                     .slots  = std::vector<std::vector<capture_slot>>(arms.size()),
                     .src    = src};
    for (const auto& root : roots) { m.roots.emplace_back(root.address); }
    // Only an arm the tree reaches gets a body
    std::vector<bool> reached(arms.size(), false);
    for (usize i{0}; i < rows.size(); ++i) {
        if (tree.row_reached[i]) { reached[rows[i].arm] = true; }
    }
    for (usize a{0}; a < arms.size(); ++a) {
        m.bodies.emplace_back(reached[a] ? stdx::option<gir::segment_id>{a_.new_segment()}
                                         : stdx::none);
    }

    // One slot per captured name per arm
    for (const auto& row : rows) {
        if (!reached[row.arm]) { continue; }
        for (const auto& [at, site] : under(row)) {
            auto&      slots{m.slots[row.arm]};
            const auto name{capture_name(site.capture)};
            if (std::ranges::any_of(slots, [&](const capture_slot& s) { return s.name == name; })) {
                continue;
            }

            auto&      cap_type{*TRY(capture_type(site, roots[at].access))};
            const bool is_alias{site.capture.modifier.is_ref() || site.capture.modifier.is_ptr()};
            const bool is_void{cap_type.get_kind() == types::type_kind::VOID_};
            const bool unread{destructures && row.arm == 0};
            const auto slot{is_void || unread
                                ? gir::value{}
                                : gir::value{a_.builder_.emit_alloca(cap_type), cap_type}};
            slots.emplace_back<capture_slot>({.name      = name,
                                              .type      = &cap_type,
                                              .address   = slot,
                                              .is_void   = is_void,
                                              .is_alias  = is_alias,
                                              .is_unread = unread});
        }
    }

    TRY(emit_decision(m, tree.root));

    const auto ruled_out{subjects.size() == 1
                             ? arms_ruled_out(arms.size(), rows, subjects.front().scrutinee)
                             : std::vector<bool>(arms.size(), false)};
    std::vector<incoming> arrivals;
    bool                  unroll_failed{false};
    for (usize a{0}; a < arms.size(); ++a) {
        // Another copy of an `unroll` arm would only go wrong the same way
        if (!reached[a] || (unroll_failed && arms[a].unrolled)) { continue; }
        const auto reported{a_.comp_.mark_reports()};
        a_.switch_to(*m.bodies[a]);
        bind_slots(m, a);
        TRY(note_taken(inst, a, rows, tested));
        const auto end_subjects{gsl::finally([&] { a_.subject_scopes_.pop_back(); })};
        auto       before{a_.enter_skipped_arm()};
        // An arm a known subject never reaches keeps its type errors but runs no checks
        a_.untaken_ += ruled_out[a] ? 1 : 0;
        auto analyzed{a_.analyze_body(arms[a].body)};
        a_.untaken_ -= ruled_out[a] ? 1 : 0;
        if (ruled_out[a] && a_.drop_skipped_errors(std::move(before))) { continue; }
        const auto out{TRY(std::move(analyzed))};
        unroll_failed |= arms[a].unrolled && a_.comp_.keeps_error_since(reported);
        if (a_.terminated()) { continue; }

        // What a destructuring binds has no value once its `else` carries on
        if (binding_else && *binding_else == a) {
            return a_.comp_.report(a_.u_,
                                   a_.src_of(arms[a].body.empty()
                                                 ? *as_inst(arms[a].patterns.front())
                                                 : arms[a].body.front()),
                                   sema::error::ILLEGAL_MATCH_PATTERN,
                                   "The `else` of a destructuring can't carry on: nothing it binds "
                                   "would have a value");
        }

        if (out.yielded) {
            arrivals.emplace_back<incoming>(
                {.seg = a_.builder_.get_segment()->get_id(), .value = *out.yielded, .src = src});
        }

        a_.emit_goto(merge);
    }

    if (unroll_failed) { return stdx::err{stop::POISON}; }
    return a_.finish_merge(arrivals, merge, src);
}

} // namespace ghoti::sema::analysis
