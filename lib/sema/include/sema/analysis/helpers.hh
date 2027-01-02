#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/attributes.hh"
#include "ast/id.hh"
#include "sema/analysis/instance.hh"
#include "sema/context.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// Whether both were lowered from one node
[[nodiscard]] inline auto same_node(const source& a, const source& b) -> bool {
    const auto x{a.as_opt<ast::node_id>()};
    const auto y{b.as_opt<ast::node_id>()};
    return x && y && x->get_index() == y->get_index();
}

// `@compileError`'s message, read from its string literal argument
[[nodiscard]] auto compile_error_message(const module_t& m, gsl::span<const ref> args)
    -> std::string;

// The spelling of an operator tag in diagnostics, `+` for `add`
[[nodiscard]] auto operator_spelling(tag t) noexcept -> std::string_view;
// Why `fn_type` can't cross a C boundary on a target with no C ABI model, when it can't
[[nodiscard]] auto unmodeled_c_abi(const sema::context& ctx, const types::type& fn_type)
    -> stdx::option<std::string>;

// `value` as a `type` constant, at the narrowest integer width that holds it
[[nodiscard]] auto intern_int(ip::pool& pool, const big_int& value, types::type& type) -> ip::index;
// An array's length as a `type` constant, one that is unknown keeping the parameter it stands for
[[nodiscard]] auto intern_length(ip::pool& pool, const types::element_count& len, types::type& type)
    -> ip::index;
// An integer of any width as the nearest `format` float, rounded once
[[nodiscard]] auto float_of_int(const big_int& value, float_format format) -> f128;
// Whether a type is `mut?` itself or views a `mut?` place
[[nodiscard]] auto holds_poly(const types::type& type) -> bool;
// `holds_poly`, also looking into a union's payloads
[[nodiscard]] auto carries_poly(const types::type& type) -> bool;

// Whether a value holds a compile-time address, whose memory a call may read or change
[[nodiscard]] auto holds_memory(const ip::pool& pool, ip::index at) -> bool;
// What the frame a pinned type holds belongs to, as "generator", empty when it holds none
[[nodiscard]] auto pinned_part(const sema::context& ctx, const types::type& t) -> std::string_view;
// The low `bits` of an integer's two's complement pattern, read as signed or unsigned
[[nodiscard]] auto wrap_int(const big_int& value, u64 bits, bool is_signed) -> big_int;

// What an array or slice holds
[[nodiscard]] auto element_type_of(types::type& t) -> stdx::option<types::type&>;

// Whether `d`'s value is the function literal `func` itself
[[nodiscard]] auto declares_literal(const module_t& m, const decl& d, inst_id func) -> bool;
// Whether an attribute list holds `@[discardable]` with no condition or a `true` one
[[nodiscard]] auto lists_discardable(const module_t& m, gsl::span<const inst_id> attrs) -> bool;
// The places among `func`'s parameters of those marked `mark`, as `@[releases]` marks them
[[nodiscard]] auto params_marked(const module_t& m, inst_id func, u32 mark) -> std::vector<usize>;
// The argument slot a function's parameter takes, by its place among those written
[[nodiscard]] auto slot_of_param(const instance& fn, usize place) -> stdx::option<usize>;
// Whether `fn` was made for the calls that leave defaults off
[[nodiscard]] auto is_default_helper(const instance& fn) -> bool;
// Whether an attribute list holds `kind`, whatever its arguments
[[nodiscard]] auto lists_attribute(const module_t&          m,
                                   gsl::span<const inst_id> attrs,
                                   ast::attribute_kind      kind) -> bool;

// An element as a container of `constant` mutability holds it. A pointer, reference or slice keeps
// its own mutability, which is its pointee's
[[nodiscard]] auto element_view(sema::context& ctx, types::type& elem, bool constant)
    -> types::type&;

// Whether a value of `type` holds a `type` somewhere, which only exists at compile time
[[nodiscard]] auto holds_types(const types::type& type) -> bool;

// The well-known type a parameter's or return's type body yields directly, if any
[[nodiscard]] auto written_type(const module_t& m, gsl::span<const inst_id> body)
    -> stdx::option<well_known>;

// A range's bounds as its record lists them
struct range_bounds {
    stdx::option<ref> lo;
    stdx::option<ref> hi;
    bool              inclusive;
};

[[nodiscard]] auto range_bounds_of(const module_t& m, inst_id range) -> range_bounds;

// A function's `impl I` parameter bounds, read where its record lists them
[[nodiscard]] auto impl_bounds_of(record_reader& rec) -> std::vector<impl_bound>;
// Whether the literal `func` is written with no body, as a type is
[[nodiscard]] auto is_bodyless(const module_t& m, inst_id func) -> bool;
// Whether `func` is an `async fn` (true) or a `gen fn` (false), none when it's neither
[[nodiscard]] auto frame_kind_of(const module_t& m, inst_id func) -> stdx::option<frame_kind>;

// Whether a function ends in a C-variadic `...`
[[nodiscard]] auto is_variadic(const module_t& m, inst_id func) -> bool;

// Whether a type body spells `auto` behind pointers, references, slices or an array
[[nodiscard]] auto is_auto_pattern(const module_t& m, gsl::span<const inst_id> body) -> bool;

// The name a generic's instances are written with, `Type.name` for a member of a type
[[nodiscard]] auto generic_source_name(const generic_fn& g) -> std::string;

// The name of `g` as a call writes it, without the type that has it
[[nodiscard]] auto called_name(const generic_fn& g) -> std::string;

// Whether a parameter's type is written as a reference, which borrows a value passed for it
[[nodiscard]] auto takes_reference(const module_t& m, inst_id param) -> bool;

// The function a member's value is, through the closure over associated items it may be
[[nodiscard]] auto declared_func(const module_t& m, const decl& d) -> stdx::option<inst_id>;

// The `param` instructions of a function's parameter body, which also holds what its `impl`
// bounds name
[[nodiscard]] auto params_of(const module_t& m, gsl::span<const inst_id> body)
    -> std::vector<inst_id>;

// Each value the literal `init` lists, by its field or its place
[[nodiscard]] auto fields_given(const module_t& m, inst_id init)
    -> std::vector<std::pair<std::string, ref>>;

// Which of `params` the instruction `root` reads, in the bodies it runs too
[[nodiscard]] auto params_read(const module_t& m, inst_id root, gsl::span<const inst_id> params)
    -> std::vector<usize>;

// The calling convention a `func` record settled on
[[nodiscard]] auto conv_of(const module_t& m, inst_id func) -> ast::calling_convention;

// Whether a binding's value lives on past one use, so its spill is reused
[[nodiscard]] constexpr auto is_binding(tag t) noexcept -> bool {
    return t == tag::param || t == tag::let_value || t == tag::bind;
}
// An integer constant's value, none for any other kind of constant
[[nodiscard]] auto int_of(const ip::value& v) -> stdx::option<big_int>;
// The integer an interned constant holds, none for a type or any other kind of constant
[[nodiscard]] auto int_of(const ip::pool& pool, ip::index i) -> stdx::option<big_int>;
// An interned constant's data as a `T`, none for a type or a constant holding something else
template <typename T>
[[nodiscard]] auto known_as(const ip::pool& pool, ip::index i)
    -> decltype(pool.value_at(i).data.template as_opt<T>()) {
    if (pool.is_type(i)) { return {}; }
    return pool.value_at(i).data.template as_opt<T>();
}
// Whether an interned constant holds a `T`, which a type never does
template <typename T> [[nodiscard]] auto known_is(const ip::pool& pool, ip::index i) -> bool {
    return !pool.is_type(i) && pool.value_at(i).data.template is<T>();
}
// What a known `Option` holds, none when it is empty or isn't an option
[[nodiscard]] auto option_payload(const ip::pool& pool, ip::index i) -> stdx::option<ip::index>;

// The position a call writes the argument for parameter slot `slot` at, from 1
[[nodiscard]] auto written_position(const instance& fn, usize slot) -> usize;

// What a function literal's signature says about its `self` and how many parameters it takes
struct self_shape {
    bool                         has_self{false};
    ast::type_modifier::modifier how{ast::type_modifier::modifier::VALUE};
    usize                        count{0};
};
[[nodiscard]] auto shape_of_signature(const module_t& m, inst_id func) -> self_shape;

// An interface's associated type (`types`) or constant, with whether it has a default
struct associated_item {
    std::string_view name;
    bool             defaulted;
};
[[nodiscard]] auto associated_items(const module_t& m, inst_id iface, bool types)
    -> std::vector<associated_item>;

// Whether `subject` is a `dyn` of the bound's interface, its named associated types as written
[[nodiscard]] auto dyn_meets(types::type& subject, types::type& iface) -> bool;

} // namespace ghoti::sema::analysis
